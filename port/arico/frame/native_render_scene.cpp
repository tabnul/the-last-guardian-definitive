// SPDX-License-Identifier: GPL-2.0-or-later
// See native_render_scene.h. Each section is written from our notes on RenderScene, a reading of the engine's code
// (for understanding only) and the disassembly of the section's boundaries.
//
// Full rewrite (owner 2026-11-29), stage by stage in the engine's order; each stage is a mid hook from its start to the next stage, so every stage runs and is checked
// on its own while the engine's code still does the rest. A stage writes what the code after it reads (registers, and the stack slots found with the eboot disassembly
// and an analysis of its stack slots). When every stage is ours the chain becomes one function.
//
// S1, the cascade shadow maps (line notes L301-594; view + 0xa49 cascades, their depth targets render device + 0x41b8[i], their views view + 0x7a8[i]).
// Pass 1, per cascade: cascades 0 and 1 are cleared (depth 1.0 from ShadowClearDepth, or 0 when view + 0xa10 is 0); cascade 2 is skipped when it has no static cache
// (view + 0xa1c == 0), else it gets the cached static shadow (view + 0xa28 texture, the engine's fullscreen depth copy StaticDepthCopy) when the cache is valid (view + 0xa14)
// or is cleared; cascade 3 (only with view + 0xa20 set): with the cache mode (view + 0xa18) its cached texture (view + 0xa30) is copied in when there is one (and the
// cascade then needs no redraw), else it is cleared; cascades 4+ are cleared. Every cleared cascade gets its bit for the depth decompress at the end.
// Pass 2, per cascade that is drawn (0 unless view + 0x9d0 < 0, 0 / 1 only with view + 0xa10, 2 only when it was not filled from its cache, 3 only while view + 0xa20,
// 4+ always): depth-stencil / blend (factors ShadowBlendFactors, mask -1) / rasterizer states of the shadow pass, a square viewport of the shadow size (render device + 0x4118),
// no colour targets, its depth target; when its view has draws (+ 0x480): the view constants (ViewConstants into render device + 0x2910, LOD value view + 0x360) and its
// Z pass (pass record: list view + 0x478, kind i + 5, `static` = the cache flag of that cascade, view + 0xa08, mode 3).
// Then the cleared cascades are decompressed. At the hook r13 = the render device, r14 = the view; the code after reads only r13 / r14.
//
// S2, the scene setup (L595-790). scene = view + 0x448, env = scene + 0x2b0 (its flags + 0x2e8, feature bits + 0x2e4). The main view's default environment texture set
// (GetDefaultEnvTexture of the view's render object view + 0x290) is fetched and the previous frame's environment depth (render device + 0x3a8 -> + 0x30) is
// cleared (depth 1.0, stencil 0x80, both). The view constants and the jitter / random table (JitterTable) go into render device + 0x2910. The shader feature mask is built
// from the env bits (bits 0, 1, 3 kept; bit 4 -> 0x20, bit 5 -> 0x40; bit 6 -> 0x10; bit 7 -> 4; bits 8-10 -> 0x80-0x200) and a sun-shadow flag (mask bit 0x40: env + 0x2e0
// == 1). On a camera cut (FrameData + 0x31ea8) the env texture holder's + 0x108 is cleared. The 10 global constant buffers are bound on the compute stage (context virtual
// + 0x28). The view's sun / sky rows (view + 0x370 .. 0x3af) and counts (+ 0x2b8 probes, + 0x2d0 lights, + 0x2e8, + 0x300, + 0x3d0) are kept for the later stages; the
// render device takes the probe / light / item counts (+ 0x18 / + 0x1c / + 0x24). The four projector texture slots (render device + 0x4120) are reset to the resource
// system's default (engine core + 0x38 -> + 0x30, reference counted; an old texture whose last reference goes is destroyed when the thread may, else handed to the
// deferred delete). What the code after reads: r11 = the view, r13 = the render device, and the stack slots listed in Out (offsets from rsp).
//
// S3, the light records (L800-1553): see engine-ownership-notes.md "S3 light records" for the record layout and the order of the float operations (kept, so the records
// match the engine's to the bit where the engine's order is known; the inverse projection is a plain cofactor inverse and is checked with a tolerance).
//
// S4, the scene records. Probes: view + 0x2b0 (0x60 each) into the buffer + 0x4428 (0x80 each: rows 1, 0, 2, 3, 4, 5, then 32 zero bytes). Items
// (view + 0x3c8, count + 0x3d0, sorted by the engine's comparator ItemCompare when 2 or more): two passes (buffers + 0x4430 / + 0x4438, pass 1 = the items whose
// object's kind word is 0x200), 0x100 per item from its + 0xb0 block, bounds, colours and flags; the item keeps its index at + 0x2d4. Decals (view + 0x2e0, count
// + 0x2e8) and the second decal list (view + 0x2f8, count + 0x300): 0x240 records by the engine's decal record writer ViewConstantsWriter into the buffer + 0x3ff8 after its
// first + 0x3ff0 records (mapped no-overwrite when that is not 0); the decals with a projector texture (flag 0x20, no spot shadow, projector slots left) also get a
// light-style 0x170 record in + 0x4440 (count + 0x4414) and take a projector slot. Then the scene constant block (render device + 0x3180, 0xc0 bytes: sky / sun rows,
// counts, the environment texture's size) is written into the buffer + 0x3240, and the two shadow-caster lists (+ 0x87e0, + 0x8808) are filled by CasterList.
// After: rbx = the view, r13 = the render device, rsp + 0x60 = render device + 0x87e0.
//
// S5. The first post stage is recorded on the async context (swapchain + 0x78[+ 0x38], PostFilterDriver PostFilterDriver) unless the env flag or the debug
// flag is set; it returns up to two labels (rsp + 0x500 / + 0x510). The G-buffer target set of the default env textures (4 targets + velocity unless env + 0x59 bit 0,
// depth = the previous env depth, viewport of the render object's size), the velocity target cleared; depth pre-passes of view + 0x700, view + 0x478 (only when it
// has draws, its own blend / depth-stencil) and view + 0x6d0 (each in the Pro target-7 bracket ProOn / ProOff). The graphics stream then waits for the
// first label (the engine writes a WAIT_REG_MEM packet here; under our backend the async work is in the graphics stream's order already, the wait is census only, so
// no packet is written), clears env + 0x60 / + 0x68, and draws the main view's G-buffer (DrawGBufferPrimitives DrawGBufferPrimitives, velocity on unless env + 0x58 bit 8); the
// second label wait (same); then view + 0x6d0 / + 0x6e8 with the second env set's + 0x50 as the sixth target. After: r10 = the view, rbx = the render device.
//
// S6. view + 0x6b8 (when + 0x6c0): the six G-buffer targets (velocity unless env + 0x58 bit 8), the scene's two textures (scene + 0x240 / + 0x248)
// in stage-1 slots ctx + 0xa28 / + 0xa30, DrawGBufferPrimitives(kind 1, stencil 0x10), slots cleared, targets back without the sixth. Pro off; the previous env depth
// decompressed and copied into the current env's (ExCsDepthCopy, + 0x50 or + 0x58 by + 0x28); depth-stencil + 0x3c30; Pro checkerboard: the texture LOD bias by
// frame parity (ProLodBias); view + 0x760: depth only pre-pass; Pro off; EnvFinish on the current env. After: rbx = the view, r13 = the render device,
// rsp + 0x80 = view + 0x760.
//
// S7, the deferred decals (view + 0x6a0, count + 0x6a8). A unit cube (36 corners: the index table CubeIndices into the corner table CubeCorners, filled once
// from CubeCornerSource) is appended to the decal vertex buffer (render device + 0x3ff8, after its + 0x3ff0 vertices, + 0x3ff0 += 36); targets = the default env set
// (env + 0x80 targets from env + 0x50, at most 8) with the previous env depth; rasterizer + 0x3bf8, depth-stencil + 0x3c48, stage-1 slot ctx + 0xa28 = the current env
// depth view, vertex buffer + 0x3ff8 (stride 16), input layout + 0x3d68, topology 4, VS + 0x7e8. Per decal whose object (DecalObject of its id) has textures: blend by
// its mode (+ 0x158: 2 -> 3, 3 -> 4, else 2; render device + 0x3ca8[n]), PS + 0x8e8[0x40 + (+ 0xd4 bit 0) + 2 (blend 2)], its constants (decal + 0x10 .. + 0x13f) into
// the block render device + 0x3510 written to the buffer + 0x3640, its textures (DecalTextures) and a 36-vertex draw. Then the stage-1 slot table ctx + 0x980 is cleared.
// After: r9 = the view, r13 = the render device.
//
// S8, the cascade shadow constants, found with the input / output study (TLG_VKB_RS_DUMP=s8, 24 frames, 2 and 4 cascades) and checked against the
// engine's code. Row-vector matrices: V = view + 0x00 (camera view, rigid), P = view + 0x80 (projection); per cascade view cv (view + 0x7a8[i]): C0 = cv + 0x00 (its
// view, rigid), Pc = cv + 0x80 (its projection), cv + 0x40 = C0 Pc. Block render device + 0x2e20 (0x350 bytes, into the buffer + 0x3170):
//   + 0x000 + 0x40 i  = cv + 0x40 (the cascade's view-projection)
//   + 0x100 + 0x40 i  = (P^-1 (V^-1 C0)) Pc: clip of the camera -> clip of the cascade, in this float order (other orders differ by up to 0.8 % where terms cancel)
//   + 0x250 + 0x40 i  = Pc^-1 C0^-1 (identity when |det Pc| <= 1e-5)
//   + 0x200 view + 0x9d0 (splits), + 0x210 view + 0x9e0..0x9e8 * view + 0x360 and + 0x9ec, + 0x220 view + 0x9f0, + 0x230 shadow size, 1 / size, view + 0x364, 0,
//   + 0x240 the cascade count, 0, 0, 0.  P^-1 is the identity when |det P| <= 1e-5. rsp + 0x9b = the depth-pass flag (view + 0x4e0, else view + 0x720).
//
// S9: a label from the engine's label pool (AllocateFrameMemory of [GraphicsLibraryDevice] + 0x10238, 8 bytes, 64 aligned) set to 0x11; the graphics stream stores 0x10
// into it at its end of pipe (the engine writes an EOP packet; we record the backend's fence, as the InlineFenceA hook did, and write no packet); the async context
// is handed the label (its virtual + 0xb0) and waits for it before its particle work. After: rsp + 0x3c8 = the render device, r13 = the async context.
//
// S10a, on the async context A (rsp + 0xd8). The particle buffer object (FrameData + 0x29de8) gets its render texture with buffers (0x28 bytes, vtable
// BufferHolderFunctions, SetBufferHolder / MakeBufferHolder) and the index buffer object (FrameData + 0x31ed0) its buffer with views (0x48 bytes, vtable ParticleIndexHolderFunctions, CreateRenderObject stride 8)
// the first time. Then (unless the work buffers are being rebuilt, + 0x20 -> + 0x50): UAVs 0..4 = work buffers 5..9 (+ 0x60 list -> + 0x38 -> + 0x30), SRVs 0..5 =
// work buffers 0..4 (-> + 0x28) and the index view (+ 0x28), UAVs 0..5 again with + 0x48's view. When the view is not paused (view + 0xa4c == -1) and particles
// exist (FrameData + 0x29df8): CBs 12 / 13 = render device + 0x3980 / + 0x3b80, the count into + 0x3b30, the block + 0x3990 into + 0x3b80, the global simulation shader
// (render device + 0x1838) dispatched (count + 63) / 64 groups; A waits for its compute, CS cleared. The particle camera block (render device + 0x39f0 .. 0x3a2c from the
// view's camera object view + 0x298: its three rows with w 1, near, far, 1 / near, (near - far) / (far near); + 0x3b40 .. 0x3b7f = view + 0x210 .. 0x24f); CBs 12 / 13
// again; the emitter group list (FrameData + 0x29df0) locked (PublishParticleGroups); per emitter (entry -> + 0x5b0): paused views clear + 0x84; its blocks uploaded (+ 0x70 <-
// + 0x10, + 0x110 <- + 0x80, flag 1: + 0x150 <- + 0x120 with + 0x13c = the index count, flag 8: + 0x1b0 <- + 0x160, flag 0x10: + 0x1f0 <- + 0x1c0) and their dirty
// words cleared. After: r13 = the view, r15 = A, rdi = the group list, eax = its count.
//
// S11: the async context waits for its compute (virtual + 0x78); EnvFinish on the previous env; the Pro LOD bias by frame parity; the default env's
// shadow mask target (env set -> + 0x20 -> + 0x50) cleared; with cascades the cascade shadow mask pass (SunShadowMask) and per spot shadow slot its mask boxes
// (SunShadowMaskFiltered, DrawDecalBoxes) over (that target, the previous env's + 0x48 depth and + 0x50 -> + 0x48 view); Pro off; all targets unbound. After: rcx = the view,
// r13 = the render device.
//
// S12. Without a sky object (view + 0x410): the second env set's + 0x50 cleared to the sky colour SkyConstantsDefault. With one and the scene's atmosphere flag
// clear (scene + 0x2b8 -> + 0xd0 == 0): targets env2 + 0x50, env + 0x50, velocity (depth = the previous env), the sky mesh by its kind (+ 0x4c == 3: 36 indices, buffers
// render device + 0x4020 / + 0x4028, VS + 0x7f8, PS + 0xd48; else 0x8e8 indices, + 0x4030 / + 0x4038, VS + 0x828, PS + 0xd78), rasterizer + 0x3bf0, blend + 0x3ca8,
// depth-stencil + 0x3c40 (0), index format 0x39, input layout + 0x3d68, topology 4, the sky texture in stage-1 slot ctx + 0x980, one indexed draw in the Pro bracket.
// After: r9 = the view, rbx = the render device.
//
// S12b, the atmosphere path (scene + 0x2b8 = the sky settings S, scene + 0x2b0 = the env E): DrawSkyboxCloud (DrawSkyClouds) at the second env set's size
// times S + 0x12c (clamped to [Number0_1_5, 1]); with the cloud targets (render device + 0x4040 / + 0x4050): the cloud target + 0x60 alone, its viewport; the
// atmosphere block render device + 0x3810 .. 0x38cf (scattering colours from S's colour bytes times their scales (Number0_00392157_2 = 1 / 255), the sun direction from the
// view's sun (view + 0x334: + 0x340 .. 0x358) or from S + 0xb0 .. 0xbc as a quaternion's axis, the HDR scale tables Number1_34 / Number1_35 by render device globals
// + 0x18a51, S + 0x70 .. 0x153 copied) into the buffer + 0x38d0, bound at ctx + 0x2e0 and + 0x360; the atmosphere pass state (rasterizer + 0x3bf0, blend + 0x3ca8,
// depth-stencil + 0x3c40, layout + 0x3d90, topology 4, VS + 0x818, PS + 0xd68) and its 11 textures (S + 0x28 .. 0x50, E + 0x140 / + 0x148, S + 0x58 / + 0x60) in
// ctx + 0x988 .. 0x9d0; the cloud dome (render device + 0x4048: its render texture with buffers made once, vertex / index buffers, the mesh texture in ctx + 0x580,
// blend + 0x3cb0, one indexed draw); then the composite: viewport of env2, no input layout, targets env2 + 0x50, env + 0x50, velocity, depth-stencil + 0x3c40, blend
// + 0x3ca8, VS + 0x808, PS + 0xd58, the cloud target view in ctx + 0x980, a 3-vertex draw in the Pro bracket, stage-1 slots cleared.
//
// S13. With the depth flag (rsp + 0x9b, S8): in the Pro bracket, depth only on the previous env depth, depth-stencil + 0x3c28 (8): the Z passes of view
// + 0x718 (when + 0x720) and view + 0x4d8 (when + 0x4e0), pass byte + 0x14 set; then at the render object's size, blend + 0x3d58, depth-stencil + 0x3c48 (+ 0x3c68
// when scene + 0x300 bit 2) (8), targets env + 0x60 / + 0x68 (rsp + 0xa0), topology 5, VS + 0x698, PS + 0xa68, a 3-vertex draw; targets unbound, Pro off, EnvFinish
// on the previous env. Then the view's custom render items (view + 0x430, count + 0x438, + 0x238 bit 0: their virtual + 0x50 (item, view)); targets unbound;
// TileLightCull (env set + 0x38, ctx, current and previous env depth views, the env + 0x38 -> + 0x48 view, the shadow caster list rsp + 0x60,
// the view); the render object's viewport; the graphics context's compute wait (WaitForCompute); a label for the async context (as S9, no EOP packet). After:
// r12 = the view, r13 = the render device.
//
// S14. L = the lighting target set (rsp + 0xb8: env + 0x80 targets from env + 0x50, at most 8), depth = the previous env's + 0x48 view; scene textures
// T0 / T1 = scene + 0x240 / + 0x248; E = the default env set (DefaultEnvTexture: E[0] its targets, E[4] / E[7] holders); rasterizer + 0x3bf0, blend + 0x3ca8,
// depth-stencil + 0x3c18 (0), no input layout, topology 5. With lights (view + 0x480 or the second list view + 0x6d8), flags = scene + 0x300 (b0 = bit 0, b1 = bit 1):
// first set (only without b1): blend + 0x3cd0 with the second list; inputs (current env depth, the 4 G-buffer views E[0] + 0x20 .. 0x38 -> + 0x48, 0, T0, T1, E[4] ->
// + 0x20 -> + 0x48, light buffers + 0x4448 / + 0x4458, E[7] + 0x18 / + 0x90, 0, 0, + 0x4060); compute when scene + 0x2c8 -> + 0x24 == 1 (the 10 global CBs, no
// targets, UAV = L + 0x20 -> + 0x50, CS + 0x1008[b0 * 2 (+ 4 with the second list)] and + 1, two DispatchIndirect of E[7] + 0x78 at 0xc and 0, the compute wait,
// targets back), else pixel (VS + 0x698, PS + 0x8e8[0x15 + b0], a 3-vertex draw); slots cleared, blend + 0x3cd0. Second set: inputs (current env depth, the 4
// G-buffer views, 0, T1, zeros, probes + 0x87e8, + 0x4460, E[7] + 0x38 -> + 0x38, + 0x4060) plus, with b0 or b1 and a special view object (view + 0x458, + 0x270 == 3,
// + 0x258 == 7), its 7 + 3 textures (compute ctx + 0x1ac0 .., CS 9; pixel ctx + 0xac0 .., PS 0x1a / 0x1b / 0x1c by scene + 0x290); compute: DispatchWithFence
// (DispatchWithFence) of (L + 0x84 + 7) / 8 x (L + 0x88 + 7) / 8 with CS + 0x1008[8 or 9], targets back; pixel: VS + 0x6a8, PS + 0x8e8[0x19 ..], a 3-vertex draw; slots
// cleared. After: r14 = the view, r13 = the render device, r12 = E, rdx = E[0]; rsp + 0x368 / + 0x3b0 = T0 / T1, + 0x380 = L + 0x50.
//
// S15. View + 0x6c0 (not with scene + 0x300 bit 1): blend + 0x3cd0, depth-stencil + 0x3c58 (0x10), topology 5, VS + 0x698, PS + 0xa58, the lighting inputs
// (current env depth, G-buffer views, 0, T0, T1, E[4] -> + 0x20 -> + 0x48, + 0x4448, + 0x4458, E[7] + 0x18, 0, 0, 0, + 0x4060) in ctx + 0x980, a 3-vertex draw.
// Async context A: the 10 global CBs; env feature bit 7: StartAmbientOcclusion; bit 6: the AO history holder H (E2 + 0x50) flips its index (+ 0x14) when
// the view runs (+ 0xa4c == -1); without shadowed lights (render device + 0x4410 / + 0x4414) the plain AO (CS globals + 0x10e8 into H[3 + index] + 0x50),
// else the shadowed AO (12 inputs: projector views + 0x4120 .. 0x4138, shadow views + 0x4188 .. 0x41a0, + 0x4450, + 0x4470, E2[7] + 0x68, the previous history;
// CB 12 = H[8] with its jitter (when engine core + 0x1bc == 0: the "_default_env" parameters + 0x2cc / + 0x2d0, two sines of the frame counter H + 0x10),
// CS globals + 0x1008[0xe + shadowed count (1..4), else 0x13]); both dispatch (H.w + 7) / 8 x (H.h + 7) / 8. A waits for its compute and gives a label that the
// graphics stream waits for (the engine's WAIT_REG_MEM; census only here). After: r13 = the render device, r8 = the view, rsp + 0x370 = feature bit 6.
//
// S16: the shadow views' compute pass (render device + 0x4620, ctx, FrameData, the env set); the Pro LOD bias; rasterizer default, depth-stencil
// + 0x3c38; the forward passes (ForwardList) of view + 0x700 (when + 0x708; depth = the current env + 0x48) and view + 0x760 (when + 0x768;
// depth + 0x30), each with blend + 0x3ca8 and 6 targets (the first lighting target, env + 0x50 .. 0x68 (rsp + 0xa0), velocity); Pro off; EnvFinish on the
// current env; a label 0x11 the graphics stream sets to 0x10 at its end (the engine's EOP packet; the backend fence here), kept in rsp + 0x3b0; then unless scene
// + 0x300 bit 1: the Pro LOD bias and ForwardListWithTargets in the Pro bracket. After: r13 = the render device, r14 = the current env depth
// view, rbx = the env feature bits, r12 = the env set, r15 = the view, rsp + 0x368 = scene + 0x300 bit 1.
//
// S17a. Fog runs with env feature bit 0 and without the debug flag rsp + 0xb4; else on to FogConstantsEnd (rcx = the debug flag, rdx = 0). Targets
// unbound; FrameData + 0x31ef0 block B: the 4 shadow slot indices (+ 0xf0) = -1, then for each of the view's lights (+ 0x2c8, 0x1f0 bytes, count + 0x2d0) the
// render device's shadowed light slot (+ 0x43f0 order, + 0x41f0 records, mask high word of + 0x4400) with the same light object (+ 0x1d8) gets its index;
// SetShadowArea (render device, current env size), DownsampleDepth (render device, + 0x40b8, current env depth view, + 0x4090 size); V = view state [9]: SetUpOcclusionHistory
// (V + 0x300, view settings + 0xf0); one target slot (all empty); V + 0x310 .. + 0x1450 = B (0x1140 bytes), then from the view settings S (rsp + 0xc0): + 0x390
// = S + 0x90, + 0x3a0 = S + 0xb0, + 0x3ac = S + 0xa0, + 0x3c0 = S + 0xc0, + 0x3e0 = the fog colour (bytes + 0xd6, + 0xd5, + 0xd4, + 0xd7 as floats times the
// Number0_00392157_4 scale), + 0x3f0 = S + 0xe0 normalised (0 when length <= FogLengthFloor) with S + 0xec, + 0x3b4 = (int) B + 0x9c (the sample count), + 0x3b8 = 0,
// + 0x3bc = S + 0xd0, + 0x3d0 = per lane (+ 0x4404 & FogShadowMasks lane) ? ShadowBlendFactors lane : 0; UpdateSubresource (V + 0x1450 <- V + 0x310) on the graphics context.
// After: r13 = the graphics context, r14 = V, rbx = the sample count, the slots the passes read (rsp + 0x250 .. + 0x3c8).
//
// S17b, V = the fog object, all on the graphics context G. With samples: the tile grid = the screen (DisplaySize: w = bits 1..15, h = bits 17..)
// / 32; when the tile texture V + 0x1478 is missing or of another size: a new RenderTexture (0x68 bytes, LightBufferConstruct, vtable CloudObjectFunctions) created by TargetInit
// (w, h, format 0x3d, 1 mip, flags 0xa8) with its render target view (0x98 bytes: vtable SampledViewFunctions, view id from GraphicsObjectIds, the device's view count + 0x10090,
// resource + 0x40, format word 0x40000003d, ViewDescriptionInit), the tile buffer V + 0x1480 (tiles x 0x20 bytes, desc FogTileBufferDescription) with its SRV + 0x1488 and UAV + 0x1490
// ("DirectX call failed" log on errors); CB 2 = V + 0x1450; SRVs (+ 0x40c8, env G-buffer 0, V + 0x1498, + 0x14a0, 0), UAVs (tile texture + 0x50, tile UAV),
// CS + 0x1818 over the tiles, SRV 4 = the tile SRV, CS + 0x1808 over the half screen / 8; cleared. Then the half-res pass into V + 0x1460 (stage CBs ctx + 0x290 /
// + 0x310 = V + 0x1450, its viewport, rasterizer + 0x3bf8, blend + 0x3ca8, depth-stencil + 0x3c10, topology 5, VS + 0x838, PS + 0xef8, 9 inputs, 3 vertices),
// two blur dispatches (CS + 0x13e8: V + 0x1460 -> + 0x1468, CS + 0x13f8: back), the composite into V + 0x1470 (PS + 0x8e8[100, or 0x62 | shadowed with samples]),
// CBs back to + 0x2db0, the env viewport. After: r13 = the render device, r14 = the depth view, rbx = the env features, r12 = the env set, rcx = 0, rdx = 1.
//
// S18a. Without env features 0x41 or with the debug flag: CopyLightingToSpareTarget (render device, the lighting set + 0x20). Else: rasterizer + 0x3bf8,
// MakeSpareTarget at the lighting set's size, blend + 0x3ca8, depth-stencil + 0x3c18, topology 5, two targets (E[2] + 0x50, render
// device + 0x4078), sampler 0 = + 0x3ba0, inputs (E[1] -> + 0x20 -> + 0x48, the depth view, env + 0x20 -> + 0x48, E[8] -> + 0x90 -> + 0x48, scene textures
// settings + 0x140 / + 0x148, the previous env depth view, the fog composite (V + 0x1470 + 0x48) when fog is on, + 0x4060, E[0] -> + 0x38 -> + 0x48), the
// shader from the variant cache (SetShaderVariant, key {LightingVariantCallback, rsp + 0x4c (| 0x200 with HDR + 0x18a51), 1}), 3 vertices; the lighting set moves to E[2].
// After: r13 = the render device.
//
// S18b, with the depth flag (rsp + 0x9b): the Pro LOD bias; D = DefaultEnvTexture (view + 0x290); the render object's viewport; targets
// unbound; ClearRenderTargetView (D[4] + 0x50, the ShadowBlendFactors colour); view + 0xa49: SunShadowMask (cascade shadow mask); per shadowed light slot: SunShadowMaskFiltered
// (decal boxes); one target (the lighting set + 0x50) with the previous env depth, rasterizer default, blend + 0x3ca8; with view + 0x720 or + 0x4e0:
// depth-stencil + 0x3c40, ctx + 0xb10 .. = (+ 0x4080, the current env depth view, D[8] -> + 0x90 -> + 0x48, scene textures settings + 0x140 / + 0x148), the
// forward pass of view + 0x718 (mode 0), the render object's viewport, 4 targets (the lighting set + 0x50, D[0] + 0x50 .. + 0x60) with the previous env + 0x30,
// the forward pass of view + 0x4d8 (mode 2), the slots cleared; Pro off; EnvFinish on the previous env. After: rcx = the view, r12 = settings, r13 = the device.
//
// S19. With custom render items (view + 0x430, count + 0x438): targets = the lighting set (count + 0x80, list + 0x50) with the current env
// + 0x48, rasterizer + 0x3bf8, depth-stencil + 0x3c40, blend + 0x3d18, items with + 0x238 bit 2: virtual + 0x58 (item, 4, the env set). Render device + 0x2e8 =
// the lighting set + 0x20 -> + 0x48 when settings + 0x5c, else 0. The async context gives a label the graphics stream waits for (the engine's WAIT_REG_MEM,
// census only here), then waits for the graphics label of S16 (rsp + 0x3b0). Engine core + 0xf8: under its spin lock (+ 0x138, word + 0x14c) every GPU job
// entry (+ 0x138 list, count + 0x140) with state + 0x74 == 2 gets virtual + 0x30 (entry, async context, FrameData). TransparentListPass (TransparentList: device,
// lighting set, env set, current env, previous env, view, rsp + 0x528, scene + 0x300 bit 2, fog applied without bit 2). After: r13 = the device, r14 = the view.
//
// S20. View + 0x780: targets = the lighting set with the current env + 0x48, blend + 0x3ca8, rasterizer default, depth-stencil + 0x3c40,
// ctx + 0xb10 .. = (0, 0, E[8] -> + 0x90 -> + 0x48, scene textures settings + 0x140 / + 0x148), the forward pass of view + 0x778 (mode 0). The Pro LOD bias.
// Temporal resolve when (no debug flag and env features 0x88) or settings + 0x268 > 0: output O = E[1] (E[2] when E[1] is the lighting set), rasterizer
// + 0x3bf8, blend + 0x3ca8, depth-stencil + 0x3c18, topology 5, targets (O + 0x50, the history V9 + 0x14d0 [index ^ 1]) with the previous env + 0x48, 14 inputs
// (the lighting set + 0x20 view, previous depth view, E[0] + 0x20, E[8] + 0x90, scene textures, current depth view, history V9 + 0x14c0 [index], E[0] + 0x28 /
// + 0x30, the motion texture rsp + 0x58, probes + 0x87e8, + 0x4460, E[7] + 0x38 -> + 0x38), the variant cache shader (kind 2: key rsp + 0x520, or rsp + 0x380 with
// | 0x200 for HDR and & ~0x40 with rsp + 0x7c), 3 vertices, inputs cleared, the history index V9 + 0x1580 flips; else O = the lighting set. O goes to rsp + 0x3b0.
// After: rcx = the view, r12 = E, r13 = the device.
//
// S21, O = rsp + 0x3b0 (S20's output set). Custom items: targets O with the current env + 0x48, rasterizer + 0x3bf8, depth-stencil + 0x3c40,
// blend + 0x3d18, items with + 0x238 bit 3: virtual + 0x58 (item, 8, E). Without scene + 0x300 bit 1 (rsp + 0x368): FullscreenPassSequence phase 1 (device, E, O,
// previous env + 0x48, view, previous depth view). Pro off. TransparentListPass (device, O, E, previous env twice, view, rsp + 0x380, not bit 2, 0). When an
// item has bit 4: CopyLightingToSpareTarget (device, O + 0x20), targets O with the current env + 0x48, depth-stencil + 0x3c40, ctx + 0xb10 / + 0xb18 = + 0x4080, the current depth
// view, items with bit 4: virtual + 0x58 (item, 0x10, E). Then rasterizer + 0x3bf8, blend + 0x3ca8, depth-stencil + 0x3c18, vertex buffer 0 = + 0x4018 (stride
// 0x10), input layout + 0x3d68, topology 5; on a camera cut (FrameData + 0x31ea8) or engine core + 0x1bc the velocity target is cleared to 0.
// After: r12 = E, r13 = the device.
//
// S22, A = E[10], its targets T = A + 0x28. Runs when rsp + 0x370 (env feature bit 6) and shadowed lights (+ 0x4410): A + 0xc = 0; A resized
// (SetUpVolumeList) to half the previous env size when T's size * 2 differs; history H = A + 0x18 [A + 0x14] + 0x48. Pixel (settings + 0x27c bit 0 clear): T's
// viewport, stage CBs ctx + 0x2e0 / + 0x360 = A + 0x40, pass 1 into T + 0x50 (inputs 0, previous depth view, 0, H; VS + 0x718, PS + 0xb38), pass 2 into T + 0x58
// (input 0 = T[0] + 0x48; PS + 0xb48), the output set's viewport. Compute on the async context: the 10 global CBs, resource limits (virtual + 0xb8: 0x36), CB 12
// = A + 0x40, CS + 0x1148 into T[0] + 0x50, CS + 0x1158 into T[1] + 0x50 (inputs T[0] + 0x48, depth, E[7] + 0x68, H), (w + 7) / 8 x (h + 7) / 8, SRVs cleared.
// Otherwise, once (A + 0xc): T + 0x50 / + 0x58 cleared to 0 and both fast clears eliminated (EliminateFastClear). After: r12 = E, r13 = the device.
//
// S23. Render device + 0x2e0 = the output set + 0x20 -> + 0x48; with post filters (rsp + 0x9c) and no debug flag: targets unbound,
// PostFilterDriver (rsp + 0x860, device, graphics context, view, 0, count), stage-1 SRVs cleared (0x400 bytes); the display viewport (DisplayWidth: w low
// word, h high word; rsp + 0x330 / + 0x320 the floats); targets = E[3] with the current env + 0x48 and its viewport. After: r13 = the device.
//
// S24. Rsp + 0x368 = settings + 0x2e8. Without the Pro checkerboard (+ 0x8930): the final target = (E + 0x59 bit 0 and no debug
// flag) ? E[9] + 0x1548 : E[3] + 0x50 [view + 0xa4c, or 0]; the source = (AA mode rsp + 0x94 == 4) ? the output set + 0x20 -> + 0x48 : E[9] + 0x1510; one
// target, no depth, no input layout; modes 0 / 1 / 4: FullScreenPass (device, PS 0x50 / 0x5f / 0x4e, source, 0, 0, 0); modes over 4: nothing. SMAA (2 / 3) and
// the checkerboard return to the engine. After: r10 = the view, r12 = E, r13 = the device.
// SMAA, S = E[9], k = 1 - S + 0xa0, quality q = settings + 0x234, kind = settings + 0x230 (3 = temporal T2x): samplers 0 / 1 = + 0x3bb0 /
// + 0x3ba0; the edge target S + 0x90 [k] + 0x60 and the blend weights (E[4] + 0x50) cleared; no targets, no input layout, index buffer none (0x39); blend
// S + 0xe0; S + 0x100's viewport; constants S + 0xb0 = the subsample indices (kind 3: SmaaNumbersFlagged / SmaaNumbersPlain by k and rsp + 0x368 bit 1; else 0), S + 0xc0
// = (1 / w, 1 / h, w, h) into the CB S + 0xd0 (stage CBs ctx + 0x290 / + 0x310); edges (VS + 0x888, PS + 0x8e8 [table SmaaFirstShaders [q]]; colour), weights
// (VS + 0x3f8 [SmaaSecondShaders [q]], PS + 0x8e8 [SmaaThirdShaders [q]]; edges, area / search S + 0x80), the neighbourhood blend (kind 3: into S + 0x90 [k] + 0x60 with
// PS + 0xfb8, S + 0x108 = the frame counter + 0x3c0; else into the final target with PS + 0xf48; VS + 0x898, rasterizer S + 0xe8; colour, weights E[4] +
// 0x20 -> + 0x48, velocity); kind 3: the resolve into the final target (PS + 0xfc8; current and, on consecutive frames, previous S + 0x90 views, velocity).
// Then the final target with the current env + 0x30 depth, inputs cleared, S + 0xa0 flips, stage CBs back to + 0x2db0.
//
// S25. With the async AO path (settings + 0x27c bit 0) the graphics stream waits for an async label (the engine's WAIT_REG_MEM; census only
// here). Non-HDR (+ 0x18a51 == 0), no debug flag and AA mode != 4: the lit export + 0x2e0 is set to the final view (E + 0x59 bit 0: S + 0x1538, else E[3] +
// 0x20 [view + 0xa4c or 0] + 0x48), targets unbound, PostFilterDriver (rsp + 0x860, device, ctx, view, 3, rsp + 0x9c); then with + 0x3c8: 4 targets from
// + 0x2f8 at the display viewport (rsp + 0x340 = 1), else E[3] (the view's slot, or the whole set) with the current env + 0x48 at its size; the final quad
// CopyToDisplayTarget(S + 0x1510, identity, zero rect, 0); + 0x2e0 and S + 0x1510 / + 0x1518 restored. UpdateViewConstants
// (ViewConstants: rsp + 0x70, ctx, view, 1, 0.0); + 0x128 = scene + 0x304 (debug view mode). After: r12 = E, r13 = the device.
//
// S26. With view + 0x690, + 0x618 or + 0x630: screen-to-clip constants + 0x34c0 (2 / w, -2 / h, -1, 1 from engine core + 0x1d8) into the CB
// + 0x3500; + 0x618: DrawPassSlot(kind 0x11). The + 0x688 items (count + 0x690): rasterizer + 0x3bf8, blend + 0x3cb0,
// depth-stencil + 0x3c18, input layout + 0x3d70, topology 4, stage CBs + 0x2900; per item with a mesh (+ 0x30): a mesh change binds its vertex / index
// buffers (a RenderTexture holder 0x28 bytes made once: LightBufferConstruct, vtable BufferHolderFunctions, SetBufferHolder, MakeBufferHolder) and its texture (ctx + 0x580); blend by
// + 0x44 (0: + 0x3cb0, 1: + 0x3cc0, 2: + 0x3cc8); inputs = the item texture (+ 0x20) twice; the item's two texture references (+ 0x20 / + 0x28) are released;
// shaders VS + 0x418 / PS + 0x928, or with item constants (+ 0x38 kind; + 0x28e0 <- the item's 0x20 bytes into the CB + 0x2900) VS + 0x8d8 / PS + 0xfd8 for
// the "SpellBackground" kind (hash SpellBackgroundName made once); 3 x + 0x40 vertices from + 0x3c. After: SRV 0x580 cleared, CBs back to + 0x2db0; + 0x630: the
// shadow slot pass kind 0x12. After: r10 = the view, r12 = E, r13 = the device.
//
// S27: each list with its states and DrawPassList(device, view, kind, flag): + 0x648 (rasterizer
// + 0x3c08, blend + 0x3ca8, input layout + 0x3d80, VS + 0x638, kind 0x13, 1), + 0x5d0 (+ 0x3bf0, + 0x3cb0, + 0x3d80, VS + 0x628, 0xe, 1), + 0x5e8 (+ 0x3bf0,
// + 0x3cb0, + 0x3d78, VS + 0x648, 0xf, 0); depth-stencil + 0x3c40 and PS + 0x9e8 for all. After: r10 = the view, r12 = E, r13 = the device.
//
// S28. + 0x600: rasterizer + 0x3bf8, blend + 0x3cb0, depth-stencil + 0x3c18, input layout + 0x3d70, VS + 0x658, PS + 0x9f8, the indexed /
// auto passes (kind 0x10, 2). Without the final copy (rsp + 0x340) and not HDR: 4 targets from + 0x2f8 at the display viewport, cleared (UiSpriteConstants) when
// + 0x3c8 is 0. UI sprites (view + 0x670, count + 0x678): screen-to-clip constants into + 0x3500, rasterizer + 0x3bf8, blend + 0x3cb0, depth-stencil + 0x3c18,
// input layout + 0x3d70, VS + 0x408, PS + 0x8f8; per batch {texture, start + 8, count + 0xc, mesh + 0x10, kind + 0x1c}: a texture in state 2 or more
// (+ 0x60) is only released; else (with a mesh) the mesh's buffers (holder as in S26), PS by the texture format (+ 0x50: 0x54 / 0x1f -> + 0x908, 0x50 -> +
// 0x918, else + 0x8f8), input 0 = its GPU view, the texture reference released, topology table PartTopologies [kind], vertices (kind 0: 3n, 1: n + 2, 2: 2n,
// 3: n, else 0) from start. SRV 0x580 cleared. After: r12 = E, r13 = the device.
//
// A6b-a, the object id buffers. When the view has any of its six instance features on (view + 0x510 / 0x528 / 0x540 / 0x558 / 0x570 / 0x588)
// and the engine core's object system exists (App + 0xf0 -> [0]), its item list (system + 0x20, 0x50 bytes an item, count + 0x40; the number of items the GPU
// lists are sized for at + 0x28; lock + 0x50) fills three write-discard buffers of the render device for the GPU:
//   + 0x8880: per item a uint4 of the ids of its up to 4 objects at item + 0x08 / 0x10 / 0x18 / 0x20,
//   + 0x8888: the same for the objects at item + 0x28 / 0x30 / 0x38 / 0x40,
//   + 0x8890: per item one uint, the id of the object at item + 0x48.
// An object counts in the first two when it is active (+ 0x24 bit 0), not hidden (+ 0x240 bit 0 clear), placed (+ 0x21c != 0), larger than the engine's epsilon
// (+ 0x258 float > the constant at Epsilon) and has a slot (+ 0x3a8 >= 0); its id is slot + 1 (16 bits), written in order, the rest of the uint4 0. The third takes
// active objects with + 0x2d4 >= 0 (id + 0x2d4 + 1). Each buffer: the item count is read under the lock, the lock let go for the Map (context virtual + 0x98, size
// count * 16 or * 4), taken again while the ids are written, then the buffer is closed (virtual + 0xc8). At the hook r13 = the render device, rbx = the view;
// after: r13 = the render device, rcx = rbx = the view.

#include "arico/binding/native_guest.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"
#include "arico/diag/trims.h"
#include "arico/device/particle_constants.h"
// the engine computes in plain float multiplies and adds (no fused multiply-add): keep ours the same, bit for bit
#pragma clang fp contract(off)
#include <immintrin.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/scene_stack.h"
#include "arico/binding/game_image.h"
#include "arico/device/constant_places.h"
#include "arico/device/label_fence.h"
#include "arico/binding/native_hooks.h"
#include "arico/frame/native_render_scene.h"
#include "arico/frame/native_scene_cull.h"
#include "arico/frame/shadow_timing.h"
#include "arico/diag/native_test_delay.h"
#include "arico/device/frame_stream.h"
#include "arico/device/view_camera.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/constant_buffer.h"
#include "arico/binding/decal.h"
#include "arico/binding/draw_item.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/light_volume.h"
#include "arico/binding/object_functions.h"
#include "arico/binding/object_table.h"
#include "arico/binding/particle_emitter.h"
#include "arico/binding/post_targets.h"
#include "arico/binding/render_device.h"
#include "arico/binding/render_targets.h"
#include "arico/binding/render_texture.h"
#include "arico/binding/render_view.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/scene_constants.h"
#include "arico/binding/shader_tables.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/tile_targets.h"
#include "arico/binding/view_environment.h"
#include "platform/settings/tlg_settings.h"

namespace Core::NativeRenderScene {

using namespace Core::Binding;
/// Decoupling stage 1: the frame's draw lists that RenderScene CONSUMES (S26 overlay items, S28 UI sprites: each drawn item drops the frame's
/// reference) are per-tick data. While the scene is rendered more than once for one tick, only the last image releases them.
thread_local bool t_defer_consume = false;
std::atomic<u64> c_deferred_releases{0};
void SetDeferConsume(bool defer) {
    t_defer_consume = defer;
}
thread_local bool t_collect_consume = false;
std::vector<u64> g_collected; ///< the render thread's only
std::atomic<u64> c_collected{0}, c_collected_released{0};
void SetCollectConsume(bool collect) {
    t_collect_consume = collect;
}
void Collect(u64 object) {
    if (t_collect_consume && object != 0) {
        g_collected.push_back(object);
        c_collected.fetch_add(1, std::memory_order_relaxed);
    }
}
/// Decoupling stage 1: an image that is not the tick's first. Tick-owned work in RenderScene (S10: the GPU particle simulation, its emitter
/// uploads and group dispatches) runs for the tick's first image only; later images draw the simulated particles.
thread_local bool t_extra_image = false;
std::atomic<u64> c_s10_extra_skipped{0};
void SetExtraImage(bool extra) {
    t_extra_image = extra;
}
namespace {

using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::Vcall;
using NativeGuest::W;

struct SpinLock {
    std::atomic_ref<u32> word;
    explicit SpinLock(u64 address) : word(*reinterpret_cast<u32*>(address)) {}
    void Take() {
        for (u32 expected = 0; !word.compare_exchange_weak(expected, 1); expected = 0) {
            std::this_thread::yield();
        }
    }
    void Give() {
        u32 held = 1;
        word.compare_exchange_strong(held, 0);
    }
};

using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64);
using UnmapFn = void(PS4_SYSV_ABI*)(u64, u64, u32);

std::atomic<u64> ids_frames{0}, ids_items{0}, ids_map_failed{0};
std::array<std::atomic<u64>, 2> ids_items_image{}; ///< stage 2: items per twin image (kind 2 list), set while the twin census runs
extern "C" uint32_t runtime_thread_tcb_offset(void);

/// An engine object with a 32-bit reference count at + 8 (0xdeadc0de once destroyed): the engine's release.
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (NativeGuest::ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::DeferredDelete))(object); // the engine's deferred delete
    }
}

std::atomic<u64> s2_frames{0};
std::atomic<u64> s3_frames{0}, s3_lights{0}, s3_second{0}, s3_projectors{0}, s3_verify_frames{0}, s3_verify_records{0}, s3_verify_exact{0}, s3_verify_close{0},
    s3_verify_differ{0};
std::atomic<u32> s3_first_differ_offset{0xffffffffu};
std::atomic<u64> s5_frames{0}, s5_async_posts{0}, s5_waits{0}, s5_zpasses{0}, s5_gbuffer{0};
std::atomic<u64> s6_frames{0}, s6_scene_lists{0}, s6_zpasses{0};
std::atomic<u64> s7_frames{0}, s7_decals{0}, s7_frames_with{0}, s7_no_textures{0};
std::atomic<u64> s9_frames{0};
std::atomic<u64> s10a_frames{0}, s10a_simulations{0}, s10a_emitters{0}, s10_group_dispatches{0};
std::atomic<u64> s11_frames{0}, s11_spot_boxes{0};
std::atomic<u64> s12_frames{0}, s12_no_sky{0}, s12_mesh{0}, s12_atmosphere_engine{0}, s12_atmosphere{0}, s12_clouds{0};
std::atomic<u64> s12v_frames{0}, s12v_exact{0}, s12v_differ{0};
std::atomic<u32> s12v_first_offset{0xffffffffu};
thread_local u8 t_s12_ours[sizeof(AtmosphereConstants)];
thread_local bool t_s12_armed = false;
bool S12VerifyOn() {
    static const bool on = Core::Diag::Text("TLG_VKB_RS_VERIFY", "").find("s12") != std::string_view::npos;
    return on;
}
/// The atmosphere constant block (render device + 0x3810, 0xc0 bytes) into `out`, in the engine's float order.
void BuildAtmosphereBlock(u64 view, u8* out) {
    const u64 scene = R<u64>(view + offsetof(RenderView, environment));
    const u64 S = R<u64>(scene + offsetof(ViewEnvironment, sky_settings)), E = R<u64>(scene + offsetof(ViewEnvironment, settings));
    const u64 o = reinterpret_cast<u64>(out);
    const float k255 = R<float>(Global(At::Number0_00392157_2));
    const u8 hdr = R<u8>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, hdr_output));
    const float hdr_scale = R<float>(Global(At::Number1_34) + (hdr != 0 ? sizeof(float) : 0));
    const float hdr_scale2 = R<float>(Global(At::Number1_35) + 4ull * hdr);
    const auto byte = [](u64 a) { return static_cast<float>(R<u8>(a)); };
    const float sky_scale = R<float>(S + offsetof(SkySettings, sun_colour_scale)) * k255;
    const float c2 = sky_scale * byte(S + offsetof(SkySettings, sun_colour[2])), c1 = byte(S + offsetof(SkySettings, sun_colour[1])) * sky_scale, c0 = byte(S + offsetof(SkySettings, sun_colour)) * sky_scale;
    const u32 a8 = R<u32>(S + offsetof(SkySettings, second_sun_colour));
    float r2, r1, r0;
    if (R<u32>(view + offsetof(RenderView, sun.on)) == 0) {
        const float q7 = R<float>(S + offsetof(SkySettings, sun_rotation[2])), q8 = R<float>(S + offsetof(SkySettings, sun_rotation)), q152 = R<float>(S + offsetof(SkySettings, sun_rotation[1])), q156 = R<float>(S + offsetof(SkySettings, sun_rotation[3]));
        const float f172 = static_cast<float>(R<u32>(S + offsetof(SkySettings, sun_colour)) >> 24) * k255;
        W<float>(o + offsetof(AtmosphereConstants, sun_direction), (q8 * -q7 - q7 * q8) + (q152 * R<float>(Global(At::NumberMinus2_3))) * q156);
        const float f159 = q156 * q8 - q152 * q7;
        W<float>(o + offsetof(AtmosphereConstants, sun_direction[1]), f159 + f159);
        W<float>(o + offsetof(AtmosphereConstants, sun_direction[2]), (q152 * q152 - q7 * q7) - (q156 * q156 - q8 * q8));
        W<u32>(o + offsetof(AtmosphereConstants, sun_direction[3]), 0);
        W<float>(o + offsetof(AtmosphereConstants, sun_colour), c2);
        W<float>(o + offsetof(AtmosphereConstants, sun_colour[1]), c1);
        W<float>(o + offsetof(AtmosphereConstants, sun_colour[2]), c0);
        W<float>(o + offsetof(AtmosphereConstants, sun_colour[3]), f172);
        const float t = k255 * R<float>(S + offsetof(SkySettings, second_sun_colour_scale));
        const float g = t * hdr_scale;
        r2 = (byte(S + offsetof(SkySettings, second_sun_colour[2])) * hdr_scale) * t;
        r1 = g * byte(S + offsetof(SkySettings, second_sun_colour[1]));
        r0 = g * static_cast<float>(a8 & 0xff);
    } else {
        std::memcpy(out + offsetof(AtmosphereConstants, sun_direction), reinterpret_cast<const void*>(view + offsetof(RenderView, sun.direction)), 0x10);
        W<float>(o + offsetof(AtmosphereConstants, sun_colour), c2 * R<float>(view + offsetof(RenderView, sun.colour)));
        W<float>(o + offsetof(AtmosphereConstants, sun_colour[1]), c1 * R<float>(view + offsetof(RenderView, sun.colour[1])));
        W<float>(o + offsetof(AtmosphereConstants, sun_colour[2]), c0 * R<float>(view + offsetof(RenderView, sun.colour[2])));
        W<u32>(o + offsetof(AtmosphereConstants, sun_colour[3]), R<u32>(view + offsetof(RenderView, sun.colour[3])));
        const float t = R<float>(S + offsetof(SkySettings, second_sun_colour_scale)) * k255;
        r2 = ((c2 * hdr_scale) * byte(S + offsetof(SkySettings, second_sun_colour[2]))) * t;
        r1 = ((c1 * hdr_scale) * t) * byte(S + offsetof(SkySettings, second_sun_colour[1]));
        r0 = ((c0 * hdr_scale) * t) * static_cast<float>(a8 & 0xff);
    }
    W<float>(o + offsetof(AtmosphereConstants, second_sun_colour), r2);
    W<float>(o + offsetof(AtmosphereConstants, second_sun_colour[1]), r1);
    W<float>(o + offsetof(AtmosphereConstants, second_sun_colour[2]), r0);
    W<float>(o + offsetof(AtmosphereConstants, second_sun_colour[3]), static_cast<float>(a8 >> 24) * k255);
    const float u = k255 * R<float>(S + offsetof(SkySettings, base_colour_scale)), v = k255 * R<float>(E + offsetof(EnvironmentSettings, sky_tint_scale));
    W<float>(o + offsetof(AtmosphereConstants, colour), ((u * byte(S + offsetof(SkySettings, base_colour[2]))) * byte(E + offsetof(EnvironmentSettings, sky_tint[2]))) * v);
    W<float>(o + offsetof(AtmosphereConstants, colour[1]), ((byte(S + offsetof(SkySettings, base_colour[1])) * u) * v) * byte(E + offsetof(EnvironmentSettings, sky_tint[1])));
    W<float>(o + offsetof(AtmosphereConstants, colour[2]), ((static_cast<float>(R<u32>(S + offsetof(SkySettings, base_colour)) & 0xff) * u) * v) * byte(E + offsetof(EnvironmentSettings, sky_tint)));
    W<float>(o + offsetof(AtmosphereConstants, colour[3]), static_cast<float>(R<u32>(S + offsetof(SkySettings, base_colour)) >> 24) * k255);
    W<u32>(o + offsetof(AtmosphereConstants, height_falloff), R<u32>(S + offsetof(SkySettings, height_falloff)));
    W<u32>(o + offsetof(AtmosphereConstants, height_start), R<u32>(S + offsetof(SkySettings, height_start)));
    W<u32>(o + offsetof(AtmosphereConstants, height_limit), R<u32>(S + offsetof(SkySettings, height_limit)));
    W<float>(o + offsetof(AtmosphereConstants, rate), R<float>(S + offsetof(SkySettings, base_rate)) + R<float>(Global(At::NumberMinus1_10)));
    std::memcpy(out + offsetof(AtmosphereConstants, speeds[0]), reinterpret_cast<const void*>(S + offsetof(SkySettings, layer_speeds[0])), 0x10);
    std::memcpy(out + offsetof(AtmosphereConstants, offsets[0]), reinterpret_cast<const void*>(S + offsetof(SkySettings, offsets[0])), sizeof(Float4) * 3);
    W<u32>(o + offsetof(AtmosphereConstants, layer_values[0]), R<u32>(S + offsetof(SkySettings, layer_scales[0])));
    W<u32>(o + offsetof(AtmosphereConstants, layer_values[1]), R<u32>(S + offsetof(SkySettings, layer_scales[1])));
    W<u32>(o + offsetof(AtmosphereConstants, layer_values[2]), R<u32>(S + offsetof(SkySettings, layer_height)));
    W<u32>(o + offsetof(AtmosphereConstants, zero_after_layers), 0);
    W<u32>(o + offsetof(AtmosphereConstants, blend_values[0]), R<u32>(S + offsetof(SkySettings, blend_strength)));
    W<u32>(o + offsetof(AtmosphereConstants, blend_values[1]), R<u32>(S + offsetof(SkySettings, blend_start)));
    W<u32>(o + offsetof(AtmosphereConstants, blend_values[2]), R<u32>(S + offsetof(SkySettings, blend_end)));
    const float density = R<float>(S + offsetof(SkySettings, density));
    W<float>(o + offsetof(AtmosphereConstants, density), density > 0.0f ? density : 0.0f);
    W<u32>(o + offsetof(AtmosphereConstants, edge_value), R<u32>(S + offsetof(SkySettings, edge_value)));
    W<float>(o + offsetof(AtmosphereConstants, brightness), hdr_scale2 * R<float>(S + offsetof(SkySettings, brightness)));
    W<u64>(o + offsetof(AtmosphereConstants, tail_values[0]), R<u64>(S + offsetof(SkySettings, tail_values[0])));
}
std::atomic<u64> s13_frames{0}, s13_depth_flag{0}, s13_callbacks{0};
std::atomic<u64> s14_frames{0}, s14_lit{0}, s14_first_compute{0}, s14_first_pixel{0}, s14_second_compute{0}, s14_second_pixel{0}, s14_special{0};
std::atomic<u64> s15_frames{0}, s15_second_pass{0}, s15_ssao{0}, s15_ao_plain{0}, s15_ao_shadowed{0}, s15_jitter{0};
std::atomic<u64> s16_frames{0}, s16_forward{0}, s16_fullscreen{0};
std::atomic<u64> s17_frames{0}, s17_fog{0}, s17_lit_slots{0};
std::atomic<u64> s17b_frames{0}, s17b_march{0}, s17b_rebuilds{0}, s17b_errors{0};
std::atomic<u64> s18a_frames{0}, s18a_applied{0};
std::atomic<u64> s18b_frames{0}, s18b_depth_flag{0}, s18b_shadow_mask{0}, s18b_boxes{0}, s18b_forward{0};
std::atomic<u64> s19_frames{0}, s19_callbacks{0}, s19_gpu_jobs{0};
std::atomic<u64> s20_frames{0}, s20_forward{0}, s20_resolve{0};
std::atomic<u64> s21_frames{0}, s21_bit3{0}, s21_bit4{0}, s21_fullscreen{0}, s21_cuts{0};
std::atomic<u64> s22_frames{0}, s22_pixel{0}, s22_compute{0}, s22_cleared{0}, s22_resized{0};
std::atomic<u64> s23_frames{0}, s23_filters{0};
std::atomic<u64> s24_frames{0}, s24_modes[6]{}, s24_pro{0}, s24_smaa{0}, s24_temporal{0};
std::atomic<u64> s25_frames{0}, s25_waits{0}, s25_post{0}, s25_engine{0}, s25_debug{0};
std::atomic<u64> s26_frames{0}, s26_items{0}, s26_holders{0};
std::atomic<u64> s27_frames{0}, s27_lists{0}, s27_spheres{0};
std::atomic<u64> s28_frames{0}, s28_list{0}, s28_sprites{0}, s28_released{0}, s28_cleared{0};
std::atomic<u64> s4_frames{0}, s4_probes{0}, s4_items{0}, s4_decals{0}, s4_decal_lights{0};
std::atomic<u64> s1_frames{0}, s1_clears{0}, s1_static_copies{0}, s1_zpasses{0};

using ClearDepthFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u32, float);
using StaticCopyFn = void(PS4_SYSV_ABI*)(u64, u32, u64, u64);
using Call2 = u64(PS4_SYSV_ABI*)(u64, u64);
using ViewConstantsFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u32, float);

/// The render device's shadow pass states and a full square viewport of the shadow map size, no colour targets, `depth` as the depth target.
void ShadowPassTarget(u64 rd, u64 depth) {
    u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states))) {
        W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states)));
        W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
        ctx = R<u64>(rd + offsetof(RenderDevice, context));
    }
    W<u64>(ctx + offsetof(GraphicsContext, blend_state), R<u64>(rd + offsetof(RenderDevice, blend_states[7])));
    std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, blend_factors)), reinterpret_cast<const void*>(Global(At::ShadowBlendFactors)), 0x10);
    W<u32>(ctx + offsetof(GraphicsContext, sample_mask), 0xffffffffu);
    W<u8>(ctx + offsetof(GraphicsContext, blend_changed), 1);
    ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(ctx + offsetof(GraphicsContext, depth_stencil_state), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states)));
    W<u32>(ctx + offsetof(GraphicsContext, stencil_reference), 0);
    W<u8>(ctx + offsetof(GraphicsContext, depth_stencil_changed), 1);
    const float size = static_cast<float>(R<u32>(rd + offsetof(RenderDevice, small_targets[1].shadow_map_size)));
    ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].x), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].y), 0);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), size);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), size);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
    W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
    ctx = R<u64>(rd + offsetof(RenderDevice, context));
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_count)), 0, TargetListSize);
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
}

bool CountsInGroup(u64 object, float epsilon) {
    return object != 0 && (R<u8>(object + offsetof(TableObject, state_flags)) & 1) != 0 && (R<u8>(object + offsetof(TableObject, other_flags)) & 1) == 0 && R<u32>(object + offsetof(TableObject, placed)) != 0 &&
           epsilon < R<float>(object + offsetof(TableObject, size)) && R<s32>(object + offsetof(TableObject, group_id)) >= 0;
}

/// One of the three id buffers: `kind` 0 / 1 the uint4 groups (objects at item + 8 + 0x20 * kind ...), 2 the single ids.
void FillIdBuffer(u64 rd, u64 sp, u64 system, SpinLock& lock, u32 kind, float epsilon) {
    lock.Take();
    const u32 sized = R<u32>(system + offsetof(ObjectTable, sized_count));
    lock.Give();
    const u32 bytes = kind == 2 ? sized << 2 : sized << 4;
    if (bytes == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    const u64 buffer = R<u64>(rd + offsetof(RenderDevice, object_id_buffers) + 8ull * kind);
    if (reinterpret_cast<MapFn>(Vcall(ctx, offsetof(ContextFunctions, map_for_writing)))(ctx, buffer, 0, 4, 0, bytes, sp + offsetof(SceneStack, scratch_b[0])) < 0) {
        ids_map_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 out = R<u64>(sp + offsetof(SceneStack, scratch_b[0]));
    lock.Take();
    const u64 items = R<u64>(system + offsetof(ObjectTable, entries));
    u32 count = 0;
    for (; count < R<u32>(system + offsetof(ObjectTable, count)); ++count) {
        const u64 item = items + sizeof(ObjectTableEntry) * count;
        if (kind == 2) {
            const u64 object = R<u64>(item + offsetof(ObjectTableEntry, single_object));
            W<u32>(out + 4ull * count, 0);
            if (object != 0 && (R<u8>(object + offsetof(TableObject, state_flags)) & 1) != 0 && R<s32>(object + offsetof(TableObject, single_id)) >= 0) {
                W<u32>(out + 4ull * count, (R<u32>(object + offsetof(TableObject, single_id)) + 1) & 0xffff);
            }
            continue;
        }
        const u64 group = out + sizeof(ObjectGroupIds) * count;
        std::memset(reinterpret_cast<void*>(group), 0, sizeof(ObjectGroupIds));
        u32 n = 0;
        for (u32 slot = 0; slot < 4; ++slot) {
            const u64 object = R<u64>(item + offsetof(ObjectTableEntry, groups) + sizeof(u64) * 4 * kind + 8ull * slot);
            if (CountsInGroup(object, epsilon)) {
                W<u32>(group + 4ull * n, (R<u32>(object + offsetof(TableObject, group_id)) + 1) & 0xffff);
                ++n;
            }
        }
    }
    lock.Give();
    reinterpret_cast<UnmapFn>(Vcall(ctx, offsetof(ContextFunctions, unmap)))(ctx, buffer, 0);
    ids_items.fetch_add(count, std::memory_order_relaxed);
    if (kind == 2) {
        if (const u32 image = Core::TestDelay::TwinImageNow(); image < 2) {
            ids_items_image[image].fetch_add(count, std::memory_order_relaxed);
        }
    }
}

} // namespace

// Shadow timing (setting shadow_stagger, Arico Engine only, off by default = every map every frame, as the game does): a far shadow map is not redrawn every frame.
// On a frame it is not redrawn the map is kept (no clear, no Z pass) and the cascade's view record gets the view / view-projection / projection it was drawn with,
// so every reader matches the map. Rates per cascade with the setting on: 1,2,3,3 = the nearest map every frame, the next every other frame, the far ones every
// third frame (Steam Deck 12-17: about +3 FPS in the garden, owner checked the picture). TLG_SHADOW_RATE=a,b,c,d sets other rates and turns it on by itself (tests).
// A far map that the level holds still is not part of this: the game asks for its drawing in one single frame. Skipping that frame left the map of the scene before
// it (or an empty one) in place for the whole scene, so such a map is always drawn when asked for.
static u32 x_keep_rate[4] = {1, 2, 3, 3};
static bool StaggerRateEnv() {
    static const bool set = [] {
        const char* r = Core::Diag::Raw("TLG_SHADOW_RATE");
        if (r == nullptr || *r == 0) {
            return false;
        }
        for (u32 n = 0; n < 4 && *r != 0; ++n) {
            char* end = nullptr;
            const unsigned long v = std::strtoul(r, &end, 10);
            x_keep_rate[n] = v < 1 ? 1 : static_cast<u32>(v);
            if (end == r || *end != ',') {
                break;
            }
            r = end + 1;
        }
        return true;
    }();
    return set;
}
static bool x_keep_have[4] = {};
static bool x_keep_was_on = false;
// Read every frame: the setting can change in the menu. Turning it on starts with every map drawn once.
static bool XKeepOn() {
    const bool on = (StaggerRateEnv() || TlgSettings::Get().shadow_stagger.load(std::memory_order_relaxed) != 0);
    if (on && !x_keep_was_on) {
        for (bool& have : x_keep_have) {
            have = false;
        }
    }
    x_keep_was_on = on;
    return on;
}
static u64 x_keep_frame = 0;
static u32 x_once_lines = 0; // log lines written about far maps drawn once
static u8 x_keep_saved[4][offsetof(RenderView, jittered_view_projection)];
static std::atomic<u64> x_keep_kept{0}, x_keep_drawn{0};

/// Two lanes on the card: the first post stage (glow, depth of field, last effects) works on the picture before and needs nothing of the new one. It is made in front of the
/// new picture's shadows, so the drawing lane has heavy work while the side lane skins and picks what is seen for those shadows. S5 takes its labels from here.
struct EarlyPost {
    u64 view = 0;
    alignas(16) u8 labels[0x18]{};
};
static thread_local EarlyPost t_early_post;
static thread_local u32 t_scene_skips_post = 0; ///< the scene settings' flag (rsp + 0xb4), as the last picture had it
std::atomic<u64> s5_early_posts{0};
void PostBeforeShadows(u64 rd, u64 view, u32 second) {
    if (!Core::TestDelay::CardLanes() || (Core::TestDelay::CardParts() & 1) == 0 || (t_scene_skips_post | second) != 0 || t_early_post.view == view) {
        return;
    }
    const u64 swapchain = R<u64>(rd + offsetof(RenderDevice, swap_chain));
    const u64 async_ctx = R<u64>(swapchain + 8ull * R<u32>(swapchain + offsetof(SwapChain, context_index)) + offsetof(SwapChain, async_contexts));
    std::memset(t_early_post.labels, 0, sizeof(t_early_post.labels));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(At::PostFilterDriver))(reinterpret_cast<u64>(t_early_post.labels), rd, async_ctx, view, 0, 0);
    t_early_post.view = view;
    s5_early_posts.fetch_add(1, std::memory_order_relaxed);
}

u64 PS4_SYSV_ABI CascadeShadows(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->r14, sp = c->rsp;
    const u32 cascades = R<u8>(view + offsetof(RenderView, cascade_count));
    t_scene_skips_post = R<u32>(sp + offsetof(SceneStack, debug_picture));
    PostBeforeShadows(rd, view, R<u32>(sp + offsetof(SceneStack, no_async_filter)));
    if (cascades != 0) {
        const bool cache2_valid = R<u32>(view + offsetof(RenderView, cascades.near_fixed)) != 0, cache_mode = R<u32>(view + offsetof(RenderView, cascades.far_fixed)) != 0;
        bool cascade3 = R<u32>(view + offsetof(RenderView, cascades.far_redraw)) != 0;
        bool draw2 = R<u32>(view + offsetof(RenderView, cascades.near_redraw)) != 0; // cascade 2 has a static cache and was not filled from it
        const float lod = R<float>(view + offsetof(RenderView, sun.lod_value));
        const float one = R<float>(Global(At::ShadowClearDepth));
        const bool near_on = R<u32>(view + offsetof(RenderView, cascades.drawn_near_count)) != 0;
        u32 cleared = 0;
        u32 kept = 0;
        const bool x_keep = XKeepOn();
        const u64 x_frame = x_keep ? x_keep_frame++ : 0;
        const auto keep = [&](u32 i, bool once) {
            if (!x_keep || i >= 4 || !ShadowTiming::Keep(x_keep_have[i], once, i, x_frame, x_keep_rate[i])) {
                return false;
            }
            std::memcpy(reinterpret_cast<void*>(R<u64>(view + offsetof(RenderView, cascade_views[0]) + 8ull * i)), x_keep_saved[i], sizeof(x_keep_saved[i]));
            kept |= 1u << i;
            x_keep_kept.fetch_add(1, std::memory_order_relaxed);
            return true;
        };
        const auto depth_target = [&](u32 i) { return R<u64>(rd + offsetof(RenderDevice, cascade_depth_views) + 8ull * i); };
        const auto clear = [&](u32 i, float depth) {
            reinterpret_cast<ClearDepthFn>(Global(At::ClearDepthStencil))(R<u64>(rd + offsetof(RenderDevice, context)), depth_target(i), 1, 0, depth);
            cleared |= 1u << i;
            s1_clears.fetch_add(1, std::memory_order_relaxed);
        };
        const auto copy_static = [&](u32 i, u64 texture) {
            const u64 gpu = reinterpret_cast<Call2>(Global(At::RenderDataOf))(rd, texture);
            reinterpret_cast<StaticCopyFn>(Global(At::StaticDepthCopy))(R<u64>(rd + offsetof(RenderDevice, context)), R<u32>(rd + offsetof(RenderDevice, small_targets[1].shadow_map_size)), depth_target(i), gpu != 0 ? R<u64>(gpu + offsetof(GpuTexture, shader_view)) : 0);
            s1_static_copies.fetch_add(1, std::memory_order_relaxed);
            x_keep_have[i] = false; // the map no longer holds the picture of the saved view
        };
        for (u32 i = 0; i < cascades; ++i) {
            if (i < 2) {
                if (!(near_on && (i == 1 || !(0.0f > R<float>(view + offsetof(RenderView, cascades.splits)))) && keep(i, false))) {
                    clear(i, near_on ? one : 0.0f);
                }
            } else if (i == 2) {
                if (!draw2) {
                    continue;
                }
                const u64 cached = R<u64>(view + offsetof(RenderView, cascades.stored_near));
                if (!cache2_valid || cached == 0) {
                    if (!keep(2, cache2_valid)) {
                        clear(2, one);
                    }
                } else {
                    copy_static(2, cached);
                    draw2 = false;
                }
            } else if (i == 3) {
                if (!cascade3) {
                    continue;
                }
                const u64 cached = R<u64>(view + offsetof(RenderView, cascades.stored_far));
                if (cache_mode && cached != 0) {
                    copy_static(3, cached);
                    cascade3 = false;
                } else {
                    if (!keep(3, cache_mode)) {
                        clear(3, one);
                    }
                }
            } else {
                clear(i, one);
            }
        }
        for (u32 i = 0; i < cascades; ++i) {
            bool cached_flag = false;
            if ((kept >> i & 1) != 0) {
                continue;
            }
            if (i == 0) {
                if (0.0f > R<float>(view + offsetof(RenderView, cascades.splits)) || !near_on) {
                    continue;
                }
            } else if (i == 1) {
                if (!near_on) {
                    continue;
                }
            } else if (i == 2) {
                if (!draw2) {
                    continue;
                }
                cached_flag = cache2_valid;
            } else if (i == 3) {
                if (!cascade3) {
                    continue;
                }
                cached_flag = cache_mode;
            }
            const u64 cascade_view = R<u64>(view + offsetof(RenderView, cascade_views[0]) + 8ull * i);
            if (cached_flag && x_once_lines < 40) {
                ++x_once_lines;
                LOG_INFO(Core, "shadow: fixed far shadow {} drawn once, {} draws{}", i, R<u32>(cascade_view + offsetof(RenderView, draw_lists[DrawList::main].count)),
                         x_keep && ShadowTiming::Keep(x_keep_have[i], false, i, x_frame, x_keep_rate[i]) ? ", on a frame Shadow timing skips" : "");
            }
            if (x_keep && i < 4) {
                std::memcpy(x_keep_saved[i], reinterpret_cast<const void*>(cascade_view), sizeof(x_keep_saved[i]));
                x_keep_have[i] = true;
                x_keep_drawn.fetch_add(1, std::memory_order_relaxed);
            }
            ShadowPassTarget(rd, depth_target(i));
            if (R<u32>(cascade_view + offsetof(RenderView, draw_lists[DrawList::main].count)) == 0) {
                continue;
            }
            reinterpret_cast<ViewConstantsFn>(Global(At::ViewConstants))(rd + offsetof(RenderDevice, frame_constants), R<u64>(rd + offsetof(RenderDevice, context)), cascade_view, 0, lod);
            const u64 pass = sp + offsetof(SceneStack, scratch_d[0]);
            W<u64>(pass + offsetof(DrawListPass, list), cascade_view + offsetof(RenderView, draw_lists[DrawList::main]));
            W<u32>(pass + offsetof(DrawListPass, kind), i + 5);
            W<u8>(pass + offsetof(DrawListPass, is_cached), cached_flag ? 1 : 0);
            W<u8>(pass + offsetof(DrawListPass, shadow_only), 0);
            W<u32>(pass + offsetof(DrawListPass, first_draw), 0);
            W<u8>(pass + offsetof(DrawListPass, skip_state), 0);
            W<u32>(pass + offsetof(DrawListPass, shadow_mask), R<u32>(view + offsetof(RenderView, cascades.shadow_mask)));
            W<u8>(pass + offsetof(DrawListPass, keep_order), 0);
            W<u8>(pass + offsetof(DrawListPass, is_reversed), 0);
            W<u32>(pass + offsetof(DrawListPass, mode), 3);
            W<u64>(pass + offsetof(DrawListPass, view), 0);
            reinterpret_cast<Call2>(Global(At::DrawZPass))(rd, pass);
            s1_zpasses.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 i = 0; i < cascades; ++i) {
            if ((cleared >> i & 1) != 0) {
                reinterpret_cast<Call2>(Global(At::DecompressDepth))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(depth_target(i) + offsetof(GraphicsView, texture)));
            }
        }
    }
    if (XKeepOn() && x_keep_frame != 0 && x_keep_frame % 600 == 0 && cascades != 0) {
        LOG_INFO(Core, "X_KEEP frames {} kept {} drawn {} cascades {} view {:x} rates {},{},{},{}", x_keep_frame, x_keep_kept.load(), x_keep_drawn.load(), cascades, view,
                 x_keep_rate[0], x_keep_rate[1], x_keep_rate[2], x_keep_rate[3]);
    }
    c->r13 = rd;
    c->r14 = view;
    s1_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::CascadeShadowsEnd);
}

u64 PS4_SYSV_ABI SceneSetup(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->r14, sp = c->rsp;
    const u64 scene = R<u64>(view + offsetof(RenderView, environment)), env = R<u64>(scene + offsetof(ViewEnvironment, settings));
    Core::Device::NoteView(view); // the main view's camera, for a feature that wants it
    W<u64>(sp + offsetof(SceneStack, view), view);
    W<u64>(sp + offsetof(SceneStack, output), R<u64>(view + offsetof(RenderView, output)));
    W<u64>(sp + offsetof(SceneStack, environment), scene);
    W<u64>(sp + offsetof(SceneStack, motion_texture), R<u64>(scene + offsetof(ViewEnvironment, textures[1])));
    const u32 env_flag = R<u32>(env + offsetof(EnvironmentSettings, change_flags)) & 1;
    const u64 env_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
    W<u64>(sp + offsetof(SceneStack, light_targets), R<u64>(env_texture + offsetof(TileTargets, target_sets[1])));
    W<u64>(sp + offsetof(SceneStack, main_targets), R<u64>(env_texture));
    reinterpret_cast<ClearDepthFn>(Global(At::ClearDepthStencil))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)), 3, 0x80, R<float>(Global(At::ShadowClearDepth)));
    const u32 bits = R<u32>(env + offsetof(EnvironmentSettings, filter_flags));
    W<u64>(sp + offsetof(SceneStack, feature_bits), bits);
    // the final AA mode: PostProcessSettings.aaType (+0x230) when its features (+0x2e4) have AA (bit 2), 0 when renderDev + 0x128 is set,
    // 4 (PostDisabled) with flags (+0x2e8) bit 0. The game's data always says SMAA_1X (every .bod, seen 2026-12-08).
    // The AA row's Off: the engine's own mode 0 (a plain copy, the three SMAA passes not run), read every frame so the menu switches it live.
    const u32 aa_type = (bits & 4) != 0 ? R<u32>(env + offsetof(EnvironmentSettings, antialiasing_kind)) : 0;
    const u32 forced = R<u32>(rd + offsetof(RenderDevice, debug_view)) == 0 && !TlgSettings::NoAaChosen() ? aa_type : 0;
    W<u64>(sp + offsetof(SceneStack, settings), env);
    W<u32>(sp + offsetof(SceneStack, debug_picture), env_flag);
    W<u32>(sp + offsetof(SceneStack, fixed_exposure), 0);
    W<u64>(sp + offsetof(SceneStack, frame_constants), rd + offsetof(RenderDevice, frame_constants));
    W<u32>(sp + offsetof(SceneStack, forced_mode), env_flag == 0 ? forced : 4);
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    reinterpret_cast<ViewConstantsFn>(Global(At::ViewConstants))(rd + offsetof(RenderDevice, frame_constants), ctx, view, 0, 0.0f);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::JitterTable))(rd + offsetof(RenderDevice, frame_constants), ctx, view, 1);
    const u32 doubled = bits * 2;
    u32 mask = ((bits & 0xb) | (doubled & 0x20) | (doubled & 0x40)) + ((bits >> 2) & 0x10) + ((bits & 0x80) != 0 ? 4 : 0);
    const u32 features = ((bits >> 1) & 0x380) | mask;
    W<u64>(sp + offsetof(SceneStack, variant_callback), Global(At::LightingVariantCallback)); // the shader variant key {callback, features, 1} the lighting / TAA passes hand to the variant cache SetShaderVariant
    W<u32>(sp + offsetof(SceneStack, variant_features), features);
    W<u32>(sp + offsetof(SceneStack, variant_count), 1);
    if ((mask & 0x40) != 0) {
        W<u32>(sp + offsetof(SceneStack, fixed_exposure), R<u32>(env + offsetof(EnvironmentSettings, exposure_source)) == 1 ? 1 : 0);
    }
    W<u32>(sp + offsetof(SceneStack, features), features);
    if (R<u32>(R<u64>(sp + offsetof(SceneStack, frame)) + offsetof(FrameData, camera_cut)) != 0) {
        W<u64>(R<u64>(env_texture + offsetof(TileTargets, post)) + offsetof(PostTargets, last_frame), 0);
    }
    u64 buffers[10] = {R<u64>(rd + offsetof(RenderDevice, frame_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, object_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)), 0, R<u64>(rd + offsetof(RenderDevice, light_mask_buffer)), R<u64>(rd + offsetof(RenderDevice, cascade_constant_buffer)),
                       R<u64>(rd + offsetof(RenderDevice, scene_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, sky_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, screen_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, decal_constant_buffer))};
    std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[0])), buffers, sizeof(buffers));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(ContextFunctions, set_constant_buffers)))(R<u64>(rd + offsetof(RenderDevice, context)), 0, 10, sp + offsetof(SceneStack, scratch_a[0]));
    std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[0])), 0, 0x40);
    W<u64>(sp + offsetof(SceneStack, tile_targets), env_texture);
    std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_b[2])), reinterpret_cast<const void*>(R<u64>(scene + offsetof(ViewEnvironment, scene_target)) + offsetof(SceneTarget, constant_row)), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, pin_row_a[0])), reinterpret_cast<const void*>(view + offsetof(RenderView, pin_points)), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_c[0])), reinterpret_cast<const void*>(view + offsetof(RenderView, pin_points[4])), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, pin_row_c[0])), reinterpret_cast<const void*>(view + offsetof(RenderView, pin_points[8])), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, pin_row_d[0])), reinterpret_cast<const void*>(view + offsetof(RenderView, pin_points[0xc])), 0x10);
    W<u64>(sp + offsetof(SceneStack, volume_decals), R<u32>(view + offsetof(RenderView, light_volumes[0].count)));
    W<u64>(sp + offsetof(SceneStack, light_count), R<u32>(view + offsetof(RenderView, lights.count)));
    W<u64>(sp + offsetof(SceneStack, projected_decals), R<u32>(view + offsetof(RenderView, light_volumes[1].count)));
    const u32 probes = R<u32>(view + offsetof(RenderView, point_lights.count));
    W<u32>(rd + offsetof(RenderDevice, frame_probe_count), probes);
    W<u32>(rd + offsetof(RenderDevice, frame_light_count), R<u32>(view + offsetof(RenderView, lights.count)));
    W<u32>(sp + offsetof(SceneStack, probe_count), probes);
    W<u32>(rd + offsetof(RenderDevice, frame_item_count), R<u32>(view + offsetof(RenderView, items.count)));
    W<u32>(rd + offsetof(RenderDevice, projector_count), 0);
    const u64 fallback = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, fallback_texture));
    for (u32 i = 0; i < 4; ++i) {
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(rd + offsetof(RenderDevice, projector_textures) + 8ull * i)).exchange(fallback);
        if (old == fallback) {
            continue;
        }
        if (fallback != 0 && R<u32>(fallback + offsetof(CountedObject, references)) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(fallback + offsetof(CountedObject, references))).fetch_add(1);
        }
        ReleaseRef32(old);
    }
    c->r11 = view;
    c->r13 = rd;
    s2_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::SceneSetupEnd);
}

namespace {
bool S3VerifyOn() {
    static const bool on = Core::Diag::Text("TLG_VKB_RS_VERIFY", "").find("s3") != std::string_view::npos;
    return on;
}
struct Vec4 {
    float x, y, z, w;
};
Vec4 Row(u64 address) {
    return R<Vec4>(address);
}
/// The 4x4 inverse of the rows r[0..3] (cofactors, row-major result); false when |det| <= eps.
bool Inverse(const Vec4 r[4], float eps, float out[16]) {
    // in double: the engine's float inverse loses up to ~1e-4 (relative) in the translation row to cancellation; ours is at least as close to the true inverse
    const double m[16] = {r[0].x, r[0].y, r[0].z, r[0].w, r[1].x, r[1].y, r[1].z, r[1].w, r[2].x, r[2].y, r[2].z, r[2].w, r[3].x, r[3].y, r[3].z, r[3].w};
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!(std::fabs(static_cast<float>(det)) > eps)) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        out[i] = static_cast<float>(inv[i] / det);
    }
    return true;
}

/// One light's record (0x170 bytes) into `record`; projector / slot bookkeeping is done by the caller (`slot`, `has_slot`, `projector`).
void BuildLightRecord(u64 rd, u64 view, u64 light, u64 record, u64 corners_out) {
    const float one = R<float>(Global(At::ShadowClearDepth));
    const Vec4 r[4] = {Row(light + offsetof(LightVolume, inverse_view_projection)), Row(light + offsetof(LightVolume, inverse_view_projection[4])), Row(light + offsetof(LightVolume, inverse_view_projection[8])), Row(light + offsetof(LightVolume, inverse_view_projection[0xc]))};
    const auto combo = [&](int k) -> Vec4 {
        switch (k) {
        case 0:
            return {r[0].x - r[1].x, r[0].y - r[1].y, r[0].z - r[1].z, r[0].w - r[1].w};
        case 1:
            return {r[0].x + r[1].x, r[0].y + r[1].y, r[0].z + r[1].z, r[0].w + r[1].w};
        case 2:
            return {r[1].x - r[0].x, r[1].y - r[0].y, r[1].z - r[0].z, r[1].w - r[0].w};
        default:
            return {-r[0].x - r[1].x, -r[0].y - r[1].y, -r[0].z - r[1].z, -r[0].w - r[1].w};
        }
    };
    Vec4 corner[8];
    for (int k = 0; k < 4; ++k) {
        const Vec4 a = combo(k);
        const float near_scale = one / (r[3].w + a.w);
        corner[k] = {(r[3].x + a.x) * near_scale, (r[3].y + a.y) * near_scale, (r[3].z + a.z) * near_scale, 1.0f};
        const float far_scale = one / ((r[2].w + a.w) + r[3].w);
        corner[4 + k] = {((r[2].x + a.x) + r[3].x) * far_scale, ((r[2].y + a.y) + r[3].y) * far_scale, ((r[2].z + a.z) + r[3].z) * far_scale, 1.0f};
    }
    std::memcpy(reinterpret_cast<void*>(corners_out), corner, sizeof(corner));
    float V[16];
    std::memcpy(V, reinterpret_cast<const void*>(view), sizeof(V));
    const float px = R<float>(light + offsetof(LightVolume, light_matrix[0xc])), py = R<float>(light + offsetof(LightVolume, light_matrix[0xd])), pz = R<float>(light + offsetof(LightVolume, light_matrix[0xe]));
    const float pvx = ((px * V[0] + V[12]) + py * V[4]) + pz * V[8];
    const float pvy = ((px * V[1] + V[13]) + py * V[5]) + pz * V[9];
    const float pvz = ((px * V[2] + V[14]) + py * V[6]) + pz * V[10];
    const float a64 = R<float>(light + offsetof(LightVolume, radius)), a6c = R<float>(light + offsetof(LightVolume, far_distance_again));
    const float range = a64 < a6c ? a64 : a6c;
    const auto to_view = [&](float x, float y, float z, float out[3]) {
        out[0] = ((y * V[4] + x * V[0]) + z * V[8]) + V[12];
        out[1] = ((y * V[5] + x * V[1]) + z * V[9]) + V[13];
        out[2] = ((y * V[6] + x * V[2]) + z * V[10]) + V[14];
    };
    if (R<float>(Global(At::Number175)) <= R<float>(light + offsetof(LightVolume, cone_angle)) || std::isnan(R<float>(light + offsetof(LightVolume, cone_angle)))) {
        const float row[4] = {pvx, pvy, pvz, range};
        std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, bounding_sphere)), row, 16);
        std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, view_position)), row, 16);
        std::memset(reinterpret_cast<void*>(record + offsetof(LightRecord, far_corners)), 0, sizeof(Float4) * 6);
    } else {
        float sx = corner[0].x, sy = corner[0].y, sz = corner[0].z;
        for (int k = 1; k < 8; ++k) {
            sx = sx + corner[k].x;
            sy = sy + corner[k].y;
            sz = sz + corner[k].z;
        }
        const float eighth = R<float>(Global(At::Number0_125_2));
        const float cx = sx * eighth, cy = sy * eighth, cz = sz * eighth;
        float radius = 0.0f;
        for (int k = 0; k < 8; ++k) {
            const float dx = corner[k].x - cx, dy = corner[k].y - cy, dz = corner[k].z - cz;
            const float d = std::sqrt((dy * dy + dx * dx) + dz * dz);
            radius = k == 0 ? d : (radius > d ? radius : d);
        }
        float c[3];
        to_view(cx, cy, cz, c);
        const float sphere[4] = {c[0], c[1], c[2], radius};
        std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, bounding_sphere)), sphere, 16);
        const float row[4] = {pvx, pvy, pvz, range};
        std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, view_position)), row, 16);
        for (int k = 0; k < 4; ++k) {
            float f[4];
            to_view(corner[4 + k].x, corner[4 + k].y, corner[4 + k].z, f);
            f[3] = 1.0f;
            std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, far_corners) + sizeof(Float4) * k), f, 16);
        }
        std::memset(reinterpret_cast<void*>(record + offsetof(LightRecord, zero_rows[0])), 0, sizeof(LightRecord::zero_rows));
    }
    std::memset(reinterpret_cast<void*>(record + offsetof(LightRecord, light_rows[8])), 0, sizeof(Float4) * 2);
    float inv[16];
    if (Inverse(r, R<float>(Global(At::Epsilon)), inv)) {
        std::memcpy(reinterpret_cast<void*>(record), inv, 0x40);
    } else {
        std::memcpy(reinterpret_cast<void*>(record), reinterpret_cast<const void*>(Global(At::LightMatrixHead)), sizeof(Float4) * 2);
        std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, inverse_projection.rows[2])), reinterpret_cast<const void*>(Global(At::LightMatrixTail)), sizeof(Float4) * 2);
    }
    W<u64>(record + offsetof(LightRecord, position), R<u64>(light + offsetof(LightVolume, light_matrix[0xc])));
    W<u32>(record + offsetof(LightRecord, position[2]), R<u32>(light + offsetof(LightVolume, light_matrix[0xe])));
    W<u32>(record + offsetof(LightRecord, range), R<u32>(light + offsetof(LightVolume, radius)));
    std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, vectors)), reinterpret_cast<const void*>(light + offsetof(LightVolume, direction)), 16);
    std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, vectors[1])), reinterpret_cast<const void*>(light + offsetof(LightVolume, cone_cosine)), 16);
    std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, vectors[2])), reinterpret_cast<const void*>(light + offsetof(LightVolume, faded_colour)), 16);
    W<u32>(record + offsetof(LightRecord, vectors[2].w), R<u32>(light + offsetof(LightVolume, shader_value)));
    W<u32>(record + offsetof(LightRecord, shape_values[0]), R<u32>(light + offsetof(LightVolume, shape_values[2])));
    W<u32>(record + offsetof(LightRecord, shape_values[1]), R<u32>(light + offsetof(LightVolume, shape_values[1])));
    W<u32>(record + offsetof(LightRecord, shape_values[2]), R<u32>(light + offsetof(LightVolume, shape_values[0])));
    W<u32>(record + offsetof(LightRecord, zero_after_shape), 0);
    std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, light_rows[0])), reinterpret_cast<const void*>(light + offsetof(LightVolume, light_row[0])), 16);
    std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, light_rows[4])), reinterpret_cast<const void*>(light + offsetof(LightVolume, shadow_colour[0])), 16);
}

/// The spot shadow slot of a shadowed light (flag 2): the atlas slot whose view's light (+ 0x2c8 -> + 0x1d8) is this light's; -1 when none.
s32 SpotSlot(u64 rd, u64 light) {
    if ((R<u32>(light) & 2) == 0) {
        return -1;
    }
    const u32 count = R<u32>(rd + offsetof(RenderDevice, shadowed_light_count));
    for (u32 s = 0; s < count; ++s) {
        const u64 slot_view = R<u64>(rd + offsetof(RenderDevice, shadowed_lights[0].light_view) + sizeof(ShadowedLight) * R<u32>(rd + offsetof(RenderDevice, shadowed_light_ids) + 4ull * s));
        if (R<u64>(R<u64>(slot_view + offsetof(RenderView, lights.data)) + offsetof(LightVolume, light)) == R<u64>(light + offsetof(LightVolume, light))) {
            return s <= 0x1f ? static_cast<s32>(s) : -1;
        }
    }
    return -1;
}

/// The per-light loop: `buffer` / `second` the mapped records; `live` does the projector slot swaps (false in the verify run: the engine does them).
void LightLoop(u64 rd, u64 view, u64 sp, u64 buffer, u64 second, bool live, u32& projectors, u32& second_count, u32& projector_frame_count) {
    const u32 count = R<u32>(view + offsetof(RenderView, lights.count));
    const u64 lights = R<u64>(view + offsetof(RenderView, lights.data));
    const u64 fallback = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, fallback_texture));
    for (u32 i = 0; i < count; ++i) {
        const u64 light = lights + sizeof(LightVolume) * i;
        const u64 record = buffer + sizeof(LightRecord) * i;
        BuildLightRecord(rd, view, light, record, sp + offsetof(SceneStack, scratch_d[0]));
        const u32 flags = R<u32>(light);
        const s32 slot = SpotSlot(rd, light);
        float weights[4] = {0, 0, 0, 0};
        if (slot >= 0 && slot < 4) {
            weights[slot] = 1.0f;
        }
        u32 projector = 0;
        const u64 texture = R<u64>(light + offsetof(LightVolume, mask_texture));
        if (projectors <= 3 && texture != 0 && (flags & 0x20) != 0 && (flags & 2) == 0 && texture != fallback && projector_frame_count <= 3) {
            ++projector_frame_count;
            if (live) {
                W<u32>(rd + offsetof(RenderDevice, projector_count), projector_frame_count);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(rd + offsetof(RenderDevice, projector_textures) + 8ull * projectors)).exchange(texture);
                if (old != texture) {
                    if (R<u32>(texture + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                        std::atomic_ref<u32>(*reinterpret_cast<u32*>(texture + offsetof(CountedObject, references))).fetch_add(1);
                    }
                    ReleaseRef32(old);
                }
                s3_projectors.fetch_add(1, std::memory_order_relaxed);
            }
            ++projectors;
            projector = projectors;
        }
        std::memcpy(reinterpret_cast<void*>(record + offsetof(LightRecord, shadow_weights)), weights, 16);
        W<u32>(record + offsetof(LightRecord, has_shadow), slot >= 0 ? 1 : 0);
        W<u32>(record + offsetof(LightRecord, zero_after_has_shadow), 0);
        W<u32>(record + offsetof(LightRecord, shadow_slot), slot >= 0 ? static_cast<u32>(slot) : 0);
        W<u32>(record + offsetof(LightRecord, projector), projector);
        if (texture != 0 && (projector | (slot >= 0 ? 1u : 0u)) != 0 && R<float>(light + offsetof(LightVolume, shadow_colour[3])) > R<float>(Global(At::Number0_15))) {
            std::memcpy(reinterpret_cast<void*>(second + sizeof(LightRecord) * second_count), reinterpret_cast<const void*>(record), sizeof(LightRecord));
            ++second_count;
        }
    }
}

struct S3Verify {
    std::vector<u8> ours, ours_second;
    u32 count{0}, second{0};
    bool armed{false};
};
thread_local S3Verify t_s3;
} // namespace

u64 PS4_SYSV_ABI LightRecords(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->r11, sp = c->rsp;
    const u32 count = R<u32>(view + offsetof(RenderView, lights.count));
    if (S3VerifyOn()) {
        // our records into a host buffer; the engine's code runs and LightRecordsVerifyEnd compares
        t_s3.ours.assign(sizeof(LightRecord) * count + sizeof(LightRecord), 0);
        t_s3.ours_second.assign(sizeof(LightRecord) * count + sizeof(LightRecord), 0);
        u32 projectors = 0, second = 0, frame_count = R<u32>(rd + offsetof(RenderDevice, projector_count));
        LightLoop(rd, view, sp, reinterpret_cast<u64>(t_s3.ours.data()), reinterpret_cast<u64>(t_s3.ours_second.data()), false, projectors, second, frame_count);
        t_s3.count = count;
        t_s3.second = second;
        t_s3.armed = true;
        return 0;
    }
    W<u32>(rd + offsetof(RenderDevice, masked_light_count), 0);
    W<u32>(sp + offsetof(SceneStack, projector_count), 0);
    if (count != 0) {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        const s32 a = reinterpret_cast<MapFn>(Global(At::DeviceContextMap))(ctx, R<u64>(rd + offsetof(RenderDevice, light_buffer)), 0, 4, 0, count * u32{sizeof(LightRecord)}, sp + offsetof(SceneStack, mapped_lights));
        const s32 b = reinterpret_cast<MapFn>(Global(At::DeviceContextMap))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, masked_light_buffer)), 0, 4, 0, 0, sp + offsetof(SceneStack, mapped_decals));
        W<u64>(sp + offsetof(SceneStack, render_device), rd);
        if ((a | b) >= 0) {
            u32 projectors = 0, second = 0, frame_count = R<u32>(rd + offsetof(RenderDevice, projector_count));
            LightLoop(rd, view, sp, R<u64>(sp + offsetof(SceneStack, mapped_lights)), R<u64>(sp + offsetof(SceneStack, mapped_decals)), true, projectors, second, frame_count);
            W<u32>(rd + offsetof(RenderDevice, masked_light_count), second);
            W<u32>(sp + offsetof(SceneStack, projector_count), projectors);
            s3_lights.fetch_add(count, std::memory_order_relaxed);
            s3_second.fetch_add(second, std::memory_order_relaxed);
        }
    }
    c->r11 = view;
    c->r13 = rd;
    s3_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::SceneLightRecordsEnd);
}

u64 PS4_SYSV_ABI LightRecordsVerifyEnd(GuestHooks::MidContext* c) {
    if (!S3VerifyOn() || !t_s3.armed) {
        return 0;
    }
    t_s3.armed = false;
    const u64 sp = c->rsp, rd = c->r13;
    if (t_s3.count == 0) {
        return 0;
    }
    const u8* engine = reinterpret_cast<const u8*>(R<u64>(sp + offsetof(SceneStack, mapped_lights)));
    if (engine == nullptr) {
        return 0;
    }
    s3_verify_frames.fetch_add(1, std::memory_order_relaxed);
    for (u32 i = 0; i < t_s3.count; ++i) {
        const u8* e = engine + sizeof(LightRecord) * i;
        const u8* o = t_s3.ours.data() + sizeof(LightRecord) * i;
        s3_verify_records.fetch_add(1, std::memory_order_relaxed);
        if (std::memcmp(e, o, sizeof(LightRecord)) == 0) {
            s3_verify_exact.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        bool close = true;
        for (u32 w = 0; w < sizeof(LightRecord); w += 4) {
            u32 ew, ow;
            std::memcpy(&ew, e + w, 4);
            std::memcpy(&ow, o + w, 4);
            if (ew == ow) {
                continue;
            }
            float ef, of;
            std::memcpy(&ef, &ew, 4);
            std::memcpy(&of, &ow, 4);
            const float tol = (w < offsetof(LightRecord, bounding_sphere) ? 1e-3f : 1e-4f) * std::max(1.0f, std::fabs(ef)); // the inverse projection: the engine's own float error (see Inverse)
            if (!(std::fabs(ef - of) <= tol)) {
                close = false;
                u32 expected = 0xffffffffu;
                if (s3_first_differ_offset.compare_exchange_strong(expected, w)) {
                    std::string text;
                    for (u32 k = 0; k < sizeof(LightRecord); k += 4) {
                        float a, b;
                        std::memcpy(&a, e + k, 4);
                        std::memcpy(&b, o + k, 4);
                        text += fmt::format(" {:x}:{}/{}", k, a, b);
                    }
                    LOG_WARNING(Render, "S3 verify: record {} differs at {:#x} (engine/ours):{}", i, w, text);
                }
                break;
            }
        }
        (close ? s3_verify_close : s3_verify_differ).fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u32>(rd + offsetof(RenderDevice, masked_light_count)) != t_s3.second) {
        s3_verify_differ.fetch_add(1000000, std::memory_order_relaxed); // the second buffer count differs
    }
    return 0;
}

namespace {
bool S4VerifyOn() {
    static const bool on = Core::Diag::Text("TLG_VKB_RS_VERIFY", "").find("s4") != std::string_view::npos;
    return on;
}

/// Where S4 writes. Live: the mapped engine buffers and the render device. Verify: host copies, compared with the engine's output at the stage end.
struct S4Out {
    bool live{true};
    u64 probes{0}, items[2]{0, 0}, decals{0}, second{0};
    bool probes_ok{false}, items_ok[2]{false, false}, decals_ok{false}, second_ok{false};
    u32 item_count[2]{0, 0}, decal_first{0}, decal_end{0}, second_count{0}, projectors{0}, frame_projectors{0};
    std::vector<u32> item_index; // verify: the + 0x2d4 values
    std::vector<u64> item_order; // verify: the sorted list
    u8 block[sizeof(SceneConstants)]{};
    u8 stack7c0[0x40]{};
};

struct S4Verify {
    bool armed{false};
    S4Out ours;
    std::vector<u8> probes, items[2], decals, second;
    u64 engine_probes{0}, engine_items[2]{0, 0};
};
thread_local S4Verify t_s4;

void BuildSceneRecords(u64 rd, u64 view, u64 sp, S4Out& o) {
    const auto map = [&](u64 buffer, u32 mode, u32 size) {
        return reinterpret_cast<MapFn>(Global(At::DeviceContextMap))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + buffer), 0, mode, 0, size, sp + offsetof(SceneStack, scratch_d[0]));
    };
    // probes
    const u32 probes = R<u32>(sp + offsetof(SceneStack, probe_count));
    if (probes != 0) {
        o.probes_ok = !o.live || map(offsetof(RenderDevice, probe_buffer), 4, probes << 7) >= 0;
        if (o.live && o.probes_ok) {
            o.probes = R<u64>(sp + offsetof(SceneStack, scratch_d[0]));
        }
        if (o.probes_ok) {
            u64 out = o.probes;
            for (u32 i = 0; i < probes; ++i, out += sizeof(ProbeRecord)) {
                const u64 src = R<u64>(view + offsetof(RenderView, point_lights.data)) + sizeof(PointLightRecord) * i;
                std::memcpy(reinterpret_cast<void*>(out + offsetof(ProbeRecord, rows)), reinterpret_cast<const void*>(src + offsetof(PointLightRecord, position)), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + offsetof(ProbeRecord, rows[1])), reinterpret_cast<const void*>(src + offsetof(PointLightRecord, colour)), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + offsetof(ProbeRecord, rows[2])), reinterpret_cast<const void*>(src + offsetof(PointLightRecord, more)), 0x40);
                std::memset(reinterpret_cast<void*>(out + offsetof(ProbeRecord, unused)), 0, 0x20);
            }
            s4_probes.fetch_add(o.live ? probes : 0, std::memory_order_relaxed);
        }
    }
    // items (verify: a sorted copy of the list, the engine sorts the real one)
    const u32 items = R<u32>(view + offsetof(RenderView, items.count));
    std::vector<u64> sorted;
    u64 list = R<u64>(view + offsetof(RenderView, items.data));
    if (items != 0) {
        if (!o.live) {
            sorted.assign(reinterpret_cast<const u64*>(list), reinterpret_cast<const u64*>(list) + items);
            list = reinterpret_cast<u64>(sorted.data());
            o.item_index.assign(items, 0xffffffffu);
        }
        if (items >= 2) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::Sort))(list, items, 8, Global(At::ItemCompare));
        }
        for (u32 pass = 0; pass < 2; ++pass) {
            o.items_ok[pass] = !o.live || map(offsetof(RenderDevice, item_buffers) + 8 * pass, 4, 0) >= 0;
            if (!o.items_ok[pass]) {
                continue;
            }
            if (o.live) {
                o.items[pass] = R<u64>(sp + offsetof(SceneStack, scratch_d[0]));
            }
            const u64 out = o.items[pass];
            u32 n = 0;
            for (u32 i = 0; i < items; ++i) {
                const u64 item = R<u64>(list + 8ull * i);
                const u64 object = R<u64>(item + offsetof(SceneItem, object));
                const u64 kind_holder = R<u64>(object + offsetof(ItemObject, kind_record));
                const u32 kind = R<u32>(kind_holder != 0 ? kind_holder + offsetof(ItemKind, kind) : object + offsetof(ItemObject, kind));
                if ((kind == 0x200 ? 1u : 0u) != pass || R<s32>(item + offsetof(SceneItem, list_slot)) == -1) {
                    continue;
                }
                const u64 r = out + static_cast<u64>(n) * sizeof(ItemRecord);
                std::memcpy(reinterpret_cast<void*>(r), reinterpret_cast<const void*>(item + offsetof(SceneItem, matrix)), 0x40);
                W<u64>(r + offsetof(ItemRecord, first_row[0]), R<u64>(item + offsetof(SceneItem, first_row[0])));
                W<u32>(r + offsetof(ItemRecord, first_row[2]), R<u32>(item + offsetof(SceneItem, first_row[2])));
                W<u32>(r + offsetof(ItemRecord, size), R<u32>(item + offsetof(SceneItem, size)));
                std::memcpy(reinterpret_cast<void*>(r + offsetof(ItemRecord, colour[0])), reinterpret_cast<const void*>(item + offsetof(SceneItem, colour[0])), 0x10);
                const float size = R<float>(item + offsetof(SceneItem, size)), floor = R<float>(Global(At::Epsilon));
                W<u64>(r + offsetof(ItemRecord, second_row[0]), R<u64>(item + offsetof(SceneItem, second_row[0])));
                W<u32>(r + offsetof(ItemRecord, second_row[2]), R<u32>(item + offsetof(SceneItem, second_row[2])));
                W<float>(r + offsetof(ItemRecord, safe_size), size > floor ? size : floor);
                W<u64>(r + offsetof(ItemRecord, third_row[0]), R<u64>(item + offsetof(SceneItem, third_row[0])));
                W<u32>(r + offsetof(ItemRecord, third_row[2]), R<u32>(item + offsetof(SceneItem, third_row[2])));
                W<u32>(r + offsetof(ItemRecord, size_again), R<u32>(item + offsetof(SceneItem, size)));
                std::memcpy(reinterpret_cast<void*>(r + offsetof(ItemRecord, fourth_row[0])), reinterpret_cast<const void*>(item + offsetof(SceneItem, fourth_row[0])), 0x10);
                W<u32>(r + offsetof(ItemRecord, list_slot), R<u32>(item + offsetof(SceneItem, list_slot)));
                W<s32>(r + offsetof(ItemRecord, packed_number), static_cast<s32>(R<float>(item + offsetof(SceneItem, shader_number))) + 0x10000);
                W<u32>(r + offsetof(ItemRecord, is_marked), (R<u32>(item + offsetof(SceneItem, item_flags)) >> 2) & 1);
                W<u32>(r + offsetof(ItemRecord, zero_at_end), 0);
                if (o.live) {
                    W<u32>(item + offsetof(SceneItem, buffer_index), n);
                } else {
                    o.item_index[i] = n;
                }
                ++n;
            }
            o.item_count[pass] = n;
            s4_items.fetch_add(o.live ? n : 0, std::memory_order_relaxed);
        }
    }
    // the environment texture's size, sky rows, the sun shadow slot (rsp + 0x7c0 .. 0x7ff, read by the block below and later stages)
    u32 env_lo = 0, env_hi = 0;
    if (const u64 size = R<u64>(R<u64>(sp + offsetof(SceneStack, tile_targets)) + offsetof(TileTargets, tile_buffers)); size != 0) {
        const u64 v = R<u64>(size);
        env_lo = static_cast<u32>(v);
        env_hi = static_cast<u32>(v >> 32);
    }
    u8* const s7c0 = o.live ? reinterpret_cast<u8*>(sp + offsetof(SceneStack, scratch_a[0])) : o.stack7c0;
    if (!o.live) {
        std::memcpy(s7c0, reinterpret_cast<const void*>(sp + offsetof(SceneStack, scratch_a[0])), 0x40);
    }
    const u32 decals = R<u32>(sp + offsetof(SceneStack, volume_decals));
    if (R<u32>(view + offsetof(RenderView, ambient_on)) != 0) {
        std::memcpy(s7c0, reinterpret_cast<const void*>(view + offsetof(RenderView, ambient_colour[0])), 0x10);
    }
    u64 sun_slot = 0;
    if (R<u32>(view + offsetof(RenderView, sun.on)) != 0) {
        std::memcpy(s7c0 + sizeof(Float4) * 2, reinterpret_cast<const void*>(view + offsetof(RenderView, sun.colour)), 0x10);
        std::memcpy(s7c0 + sizeof(Float4), reinterpret_cast<const void*>(view + offsetof(RenderView, sun.direction)), 0x10);
        u8 weights[0x80]{};
        if (R<u32>(view + offsetof(RenderView, sun.casts_shadow)) != 0) {
            const s64 slot = R<s32>(rd + offsetof(RenderDevice, shadowed_light_count));
            if (static_cast<u64>(slot) <= 0x1f) {
                sun_slot = 1;
                W<u32>(reinterpret_cast<u64>(weights) + 4 * slot, 0x3f800000);
            }
        }
        if (o.live) {
            std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), weights, 0x10);
            if (sun_slot != 0 && R<s32>(rd + offsetof(RenderDevice, shadowed_light_count)) >= 4) {
                W<u32>(sp + offsetof(SceneStack, scratch_d[0]) + 4ull * R<s32>(rd + offsetof(RenderDevice, shadowed_light_count)), 0x3f800000); // the engine's own store past the 4 weights
            }
        }
        std::memcpy(s7c0 + sizeof(Float4) * 3, weights, 0x10);
    }
    // decals
    const u32 decals2 = R<u32>(sp + offsetof(SceneStack, projected_decals));
    u32 second_count = 0;
    o.decal_first = R<u32>(rd + offsetof(RenderDevice, decal_vertex_count));
    o.decal_end = o.decal_first;
    o.projectors = R<u32>(sp + offsetof(SceneStack, projector_count));
    o.frame_projectors = R<u32>(rd + offsetof(RenderDevice, projector_count));
    if (decals + decals2 != 0) {
        const u32 first = o.decal_first;
        o.decals_ok = !o.live || map(offsetof(RenderDevice, light_volume_vertices), first != 0 ? 5 : 4, 0) >= 0;
        u64 out = 0;
        if (o.decals_ok) {
            if (o.live) {
                o.decals = R<u64>(sp + offsetof(SceneStack, scratch_d[0])) + sizeof(Float4) * first;
            }
            out = o.decals;
        }
        if (o.decals_ok && out != 0) {
            o.second_ok = !o.live || map(offsetof(RenderDevice, decal_light_buffer), 4, 0) >= 0;
            if (o.second_ok) {
                if (o.live) {
                    o.second = R<u64>(sp + offsetof(SceneStack, scratch_d[0]));
                    W<u32>(rd + offsetof(RenderDevice, volume_first_vertex[0]), first);
                }
                const u64 fallback = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, fallback_texture));
                for (u32 i = 0; i < decals; ++i, out += sizeof(DecalVertices)) {
                    const u64 light = R<u64>(view + offsetof(RenderView, light_volumes[0].data)) + sizeof(LightVolume) * i;
                    reinterpret_cast<Call2>(Global(At::ViewConstantsWriter))(out, light);
                    if ((R<u8>(light) & 0x20) == 0) {
                        continue;
                    }
                    const u64 rec = o.second + sizeof(LightRecord) * second_count;
                    std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(light + offsetof(LightVolume, camera_view_projection)), 0x40);
                    W<u64>(rec + offsetof(LightRecord, position), R<u64>(light + offsetof(LightVolume, light_matrix[0xc])));
                    W<u64>(rec + offsetof(LightRecord, position[2]), R<u64>(light + offsetof(LightVolume, light_matrix[0xe])));
                    W<u32>(rec + offsetof(LightRecord, range), R<u32>(light + offsetof(LightVolume, radius)));
                    std::memcpy(reinterpret_cast<void*>(rec + offsetof(LightRecord, vectors)), reinterpret_cast<const void*>(light + offsetof(LightVolume, direction)), 0x10);
                    std::memcpy(reinterpret_cast<void*>(rec + offsetof(LightRecord, vectors[1])), reinterpret_cast<const void*>(light + offsetof(LightVolume, cone_cosine)), 0x10);
                    std::memcpy(reinterpret_cast<void*>(rec + offsetof(LightRecord, vectors[2])), reinterpret_cast<const void*>(light + offsetof(LightVolume, colour)), 0x10);
                    W<u32>(rec + offsetof(LightRecord, vectors[2].w), R<u32>(light + offsetof(LightVolume, shader_value)));
                    const u32 flags = R<u32>(light);
                    const s32 slot = SpotSlot(rd, light);
                    float weights[4] = {0, 0, 0, 0};
                    if (slot >= 0 && slot < 4) {
                        weights[slot] = 1.0f;
                    }
                    const u64 texture = R<u64>(light + offsetof(LightVolume, mask_texture));
                    if (o.projectors > 3 || texture == 0 || (flags & 0x20) == 0 || (flags & 2) != 0 || texture == fallback || o.frame_projectors > 3) {
                        continue;
                    }
                    ++o.frame_projectors;
                    if (o.live) {
                        W<u32>(rd + offsetof(RenderDevice, projector_count), o.frame_projectors);
                        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(rd + offsetof(RenderDevice, projector_textures) + 8ull * o.projectors)).exchange(texture);
                        if (old != texture) {
                            if (R<u32>(texture + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                                std::atomic_ref<u32>(*reinterpret_cast<u32*>(texture + offsetof(CountedObject, references))).fetch_add(1);
                            }
                            ReleaseRef32(old);
                        }
                        s3_projectors.fetch_add(1, std::memory_order_relaxed);
                    }
                    ++o.projectors;
                    if (R<u64>(light + offsetof(LightVolume, mask_texture)) == 0 || !(R<float>(light + offsetof(LightVolume, shadow_colour[3])) > R<float>(Global(At::Number0_15)))) {
                        continue;
                    }
                    std::memcpy(reinterpret_cast<void*>(rec + offsetof(LightRecord, shadow_weights)), weights, 0x10);
                    W<u32>(rec + offsetof(LightRecord, has_shadow), slot >= 0 ? 1 : 0);
                    W<u32>(rec + offsetof(LightRecord, zero_after_has_shadow), 0);
                    W<u32>(rec + offsetof(LightRecord, shadow_slot), slot >= 0 ? static_cast<u32>(slot) : 0);
                    W<u32>(rec + offsetof(LightRecord, projector), o.projectors);
                    std::memcpy(reinterpret_cast<void*>(rec + offsetof(LightRecord, light_rows[0])), reinterpret_cast<const void*>(light + offsetof(LightVolume, light_row[0])), 0x10);
                    std::memcpy(reinterpret_cast<void*>(rec + offsetof(LightRecord, light_rows[4])), reinterpret_cast<const void*>(light + offsetof(LightVolume, shadow_colour[0])), 0x10);
                    W<u32>(rec + offsetof(LightRecord, shape_values[0]), R<u32>(light + offsetof(LightVolume, shape_values[2])));
                    W<u32>(rec + offsetof(LightRecord, shape_values[1]), R<u32>(light + offsetof(LightVolume, shape_values[1])));
                    W<u64>(rec + offsetof(LightRecord, shape_values[2]), 0);
                    ++second_count;
                    s4_decal_lights.fetch_add(o.live ? 1 : 0, std::memory_order_relaxed);
                }
                u32 end = first + 36 * decals;
                if (o.live) {
                    W<u32>(sp + offsetof(SceneStack, projector_count), o.projectors);
                    W<u32>(rd + offsetof(RenderDevice, volume_first_vertex[1]), end);
                }
                for (u32 j = 0; j < decals2; ++j, out += sizeof(DecalVertices)) {
                    reinterpret_cast<Call2>(Global(At::ViewConstantsWriter))(out, R<u64>(view + offsetof(RenderView, light_volumes[1].data)) + sizeof(LightVolume) * j);
                }
                end += 36 * decals2;
                o.decal_end = end;
                if (o.live) {
                    W<u32>(rd + offsetof(RenderDevice, decal_vertex_count), end);
                }
                s4_decals.fetch_add(o.live ? decals + decals2 : 0, std::memory_order_relaxed);
            }
        }
    }
    o.second_count = second_count;
    if (!o.live) {
        o.item_order = std::move(sorted);
    }
    if (o.live) {
        W<u32>(rd + offsetof(RenderDevice, decal_light_count), second_count);
    }
    // the scene constant block (render device + 0x3180, 0xc0 bytes)
    const u64 seconds = static_cast<u64>(R<u32>(rd + offsetof(RenderDevice, masked_light_count))) | static_cast<u64>(second_count) << 32;
    const u64 block = o.live ? rd + offsetof(RenderDevice, scene_constants) : reinterpret_cast<u64>(o.block);
    std::memcpy(reinterpret_cast<void*>(block), s7c0, 0x40);
    W<u64>(block + offsetof(SceneConstants, sun_shadow_slot), sun_slot);
    W<u64>(block + offsetof(SceneConstants, zero_after_shadow_slot), 0);
    W<u32>(block + offsetof(SceneConstants, light_count), R<u32>(sp + offsetof(SceneStack, light_count)));
    W<u32>(block + offsetof(SceneConstants, probe_count), R<u32>(sp + offsetof(SceneStack, probe_count)));
    W<u32>(block + offsetof(SceneConstants, tiles_x), env_lo);
    W<u32>(block + offsetof(SceneConstants, tiles_y), env_hi);
    W<u64>(block + offsetof(SceneConstants, masked_light_count), seconds);
    std::memcpy(reinterpret_cast<void*>(block + offsetof(SceneConstants, slot_68)), reinterpret_cast<const void*>(sp + offsetof(SceneStack, scratch_b[0])), sizeof(SceneConstants::slot_68));
    std::memcpy(reinterpret_cast<void*>(block + offsetof(SceneConstants, sky_rows)), reinterpret_cast<const void*>(sp + offsetof(SceneStack, pin_row_a[0])), 0x10);
    std::memcpy(reinterpret_cast<void*>(block + offsetof(SceneConstants, sky_rows[1])), reinterpret_cast<const void*>(sp + offsetof(SceneStack, scratch_c[0])), 0x10);
    std::memcpy(reinterpret_cast<void*>(block + offsetof(SceneConstants, sky_rows[2])), reinterpret_cast<const void*>(sp + offsetof(SceneStack, pin_row_c[0])), 0x10);
    std::memcpy(reinterpret_cast<void*>(block + offsetof(SceneConstants, sky_rows[3])), reinterpret_cast<const void*>(sp + offsetof(SceneStack, pin_row_d[0])), 0x10);
    if (!o.live) {
        return;
    }
    W<u32>(rd + offsetof(RenderDevice, frame_masked_light_count), R<u32>(rd + offsetof(RenderDevice, masked_light_count)));
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, R<u64>(rd + offsetof(RenderDevice, scene_constant_buffer)), 0, 0, rd + offsetof(RenderDevice, scene_constants), 0, 0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FrameHook))(R<u64>(Global(At::FrameHookObject)));
    W<u64>(sp + offsetof(SceneStack, caster_lists), rd + offsetof(RenderDevice, caster_lists));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::CasterList))(rd + offsetof(RenderDevice, caster_lists), R<u64>(rd + offsetof(RenderDevice, context)), view);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::CasterList))(rd + offsetof(RenderDevice, caster_lists[1]), R<u64>(rd + offsetof(RenderDevice, context)), view);
}

std::atomic<u64> s4v_frames{0}, s4v_checked{0}, s4v_differ{0};
std::atomic<u32> s4v_first_part{0};
std::atomic<u64> s4v_part_differ[12]{};
std::atomic<u64> s4v_index_reset{0};

void S4Compare(u32 part, const void* engine, const void* ours, u64 bytes, u64 stride = 0, u64 used = 0) {
    if (engine == nullptr || bytes == 0) {
        return;
    }
    bool same = true;
    if (stride == 0) {
        same = std::memcmp(engine, ours, bytes) == 0;
    } else {
        for (u64 at = 0; at < bytes && same; at += stride) {
            same = std::memcmp(static_cast<const u8*>(engine) + at, static_cast<const u8*>(ours) + at, used) == 0;
        }
    }
    s4v_checked.fetch_add(1, std::memory_order_relaxed);
    if (!same) {
        s4v_differ.fetch_add(1, std::memory_order_relaxed);
        s4v_part_differ[part].fetch_add(1, std::memory_order_relaxed);
        u32 expected = 0;
        if (s4v_first_part.compare_exchange_strong(expected, part)) {
            const u8* e = static_cast<const u8*>(engine);
            const u8* o = static_cast<const u8*>(ours);
            for (u64 at = 0; at + 4 <= bytes; at += 4) {
                if (std::memcmp(e + at, o + at, 4) != 0 && (stride == 0 || at % stride < used)) {
                    u32 a, b;
                    std::memcpy(&a, e + at, 4);
                    std::memcpy(&b, o + at, 4);
                    LOG_WARNING(Render, "S4 verify: part {} differs at {:#x}: engine {:#x}, ours {:#x}", part, at, a, b);
                    break;
                }
            }
        }
    }
}
} // namespace

u64 PS4_SYSV_ABI SceneRecordsProbeMapped(GuestHooks::MidContext* c) {
    if (S4VerifyOn() && t_s4.armed) {
        t_s4.engine_probes = c->rax >> 31 & 1 ? 0 : R<u64>(c->rsp + offsetof(SceneStack, scratch_d[0]));
    }
    return 0;
}

u64 PS4_SYSV_ABI SceneRecordsItemsMapped(GuestHooks::MidContext* c) {
    if (S4VerifyOn() && t_s4.armed && c->r12 < 2) {
        t_s4.engine_items[c->r12] = c->rax >> 31 & 1 ? 0 : R<u64>(c->rsp + offsetof(SceneStack, scratch_d[0]));
    }
    return 0;
}

u64 PS4_SYSV_ABI SceneRecords(GuestHooks::MidContext* c) {
    LightRecordsVerifyEnd(c); // S3's verify end sits at this address
    const u64 rd = c->r13, view = c->r11, sp = c->rsp;
    if (S4VerifyOn()) {
        // ours into host copies; the engine's code runs; SceneRecordsVerifyEnd (at SceneRecordsEnd) compares
        S4Verify& v = t_s4;
        v.ours = S4Out{};
        v.ours.live = false;
        v.probes.assign(sizeof(ProbeRecord) * R<u32>(sp + offsetof(SceneStack, probe_count)) + sizeof(ProbeRecord), 0);
        const u32 items = R<u32>(view + offsetof(RenderView, items.count));
        for (u32 p = 0; p < 2; ++p) {
            v.items[p].assign(sizeof(ItemRecord) * items + sizeof(ItemRecord), 0);
            v.ours.items[p] = reinterpret_cast<u64>(v.items[p].data());
        }
        const u32 decals = R<u32>(sp + offsetof(SceneStack, volume_decals)) + R<u32>(sp + offsetof(SceneStack, projected_decals));
        v.decals.assign(sizeof(DecalVertices) * decals + sizeof(DecalVertices), 0);
        v.second.assign(sizeof(LightRecord) * R<u32>(sp + offsetof(SceneStack, volume_decals)) + sizeof(LightRecord), 0);
        v.ours.probes = reinterpret_cast<u64>(v.probes.data());
        v.ours.decals = reinterpret_cast<u64>(v.decals.data());
        v.ours.second = reinterpret_cast<u64>(v.second.data());
        v.engine_probes = 0;
        v.engine_items[0] = v.engine_items[1] = 0;
        BuildSceneRecords(rd, view, sp, v.ours);
        v.armed = true;
        return 0;
    }
    S4Out out;
    BuildSceneRecords(rd, view, sp, out);
    W<u64>(sp + offsetof(SceneStack, view), view);
    c->rbx = view;
    c->r13 = rd;
    s4_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::SceneRecordsEnd);
}

void SceneRecordsVerifyEnd(GuestHooks::MidContext* c) {
    if (!S4VerifyOn() || !t_s4.armed) {
        return;
    }
    S4Verify& v = t_s4;
    v.armed = false;
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    s4v_frames.fetch_add(1, std::memory_order_relaxed);
    const u32 probes = R<u32>(sp + offsetof(SceneStack, probe_count));
    if (v.engine_probes != 0) {
        S4Compare(1, reinterpret_cast<const void*>(v.engine_probes), v.probes.data(), sizeof(ProbeRecord) * probes);
    }
    for (u32 p = 0; p < 2; ++p) {
        if (v.engine_items[p] != 0) {
            S4Compare(2 + p, reinterpret_cast<const void*>(v.engine_items[p]), v.items[p].data(), sizeof(ItemRecord) * v.ours.item_count[p], sizeof(ItemRecord), offsetof(ItemRecord, zero_at_end) + sizeof(u32));
        }
    }
    const u32 items = R<u32>(view + offsetof(RenderView, items.count));
    if (!v.ours.item_index.empty()) {
        // the engine sorted its list in place; ours was a sorted copy of the unsorted list, so the same order
        std::vector<u32> engine_index(items);
        for (u32 i = 0; i < items && i < v.ours.item_index.size(); ++i) {
            // the skipped items (+ 0x2d0 == -1 at the stage start; the caster lists change + 0x2d0 later in the stage) keep their old index
            engine_index[i] = v.ours.item_index[i] == 0xffffffffu ? 0xffffffffu : R<u32>(v.ours.item_order[i] + offsetof(SceneItem, buffer_index));
            if (engine_index[i] == 0xffffffffu && v.ours.item_index[i] != 0xffffffffu) {
                // reset by the item's (re)initialisation outside RenderScene (it writes -1) while the stage ran: not this stage's output
                engine_index[i] = v.ours.item_index[i];
                s4v_index_reset.fetch_add(1, std::memory_order_relaxed);
            }
        }
        S4Compare(4, engine_index.data(), v.ours.item_index.data(), 4ull * std::min<u64>(items, v.ours.item_index.size()));
        if (items == v.ours.item_order.size()) {
            S4Compare(10, reinterpret_cast<const void*>(R<u64>(view + offsetof(RenderView, items.data))), v.ours.item_order.data(), 8ull * items); // the sort order
        }
    }
    const u32 decals = R<u32>(sp + offsetof(SceneStack, volume_decals)) + R<u32>(sp + offsetof(SceneStack, projected_decals));
    if (decals != 0 && v.ours.second_ok) {
        S4Compare(5, reinterpret_cast<const void*>(R<u64>(sp + offsetof(SceneStack, pass_value_a)) + sizeof(Float4) * v.ours.decal_first), v.decals.data(), sizeof(DecalVertices) * decals);
        // + 0x40 .. 0xbf of these records is not written by S4 (the buffer's old contents, read as such by the shader): not compared
        const u8* engine_second = reinterpret_cast<const u8*>(R<u64>(sp + offsetof(SceneStack, pass_value_e)));
        for (u32 i = 0; i < v.ours.second_count && engine_second != nullptr; ++i) {
            std::memcpy(v.second.data() + sizeof(LightRecord) * i + offsetof(LightRecord, bounding_sphere), engine_second + sizeof(LightRecord) * i + offsetof(LightRecord, bounding_sphere), 0x80);
        }
        S4Compare(6, engine_second, v.second.data(), sizeof(LightRecord) * v.ours.second_count, sizeof(LightRecord), offsetof(LightRecord, light_rows[8]));
    }
    const u32 counts_engine[4] = {R<u32>(rd + offsetof(RenderDevice, decal_light_count)), R<u32>(rd + offsetof(RenderDevice, decal_vertex_count)), R<u32>(sp + offsetof(SceneStack, projector_count)), R<u32>(rd + offsetof(RenderDevice, projector_count))};
    const u32 counts_ours[4] = {v.ours.second_count, v.ours.decal_end, decals != 0 && v.ours.second_ok ? v.ours.projectors : R<u32>(sp + offsetof(SceneStack, projector_count)),
                                v.ours.frame_projectors};
    S4Compare(7, counts_engine, counts_ours, sizeof(counts_engine));
    S4Compare(8, reinterpret_cast<const void*>(rd + offsetof(RenderDevice, scene_constants)), v.ours.block, sizeof(SceneConstants));
    S4Compare(9, reinterpret_cast<const void*>(sp + offsetof(SceneStack, scratch_a[0])), v.ours.stack7c0, 0x40);
}

namespace {
using ClearRtvFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
using DrawGBufferFn = void(PS4_SYSV_ABI*)(u64, u32, u64, u64, u32, u32, u32);

void SetDefaultRasterizer(u64 rd) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states))) {
        W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states)));
        W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
    }
}
void SetBlend(u64 rd, u64 blend_field) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(ctx + offsetof(GraphicsContext, blend_state), R<u64>(rd + blend_field));
    std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, blend_factors)), reinterpret_cast<const void*>(Global(At::ShadowBlendFactors)), 0x10);
    W<u32>(ctx + offsetof(GraphicsContext, sample_mask), 0xffffffffu);
    W<u8>(ctx + offsetof(GraphicsContext, blend_changed), 1);
}
void SetDepthStencil(u64 rd, u64 field, u32 value) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(ctx + offsetof(GraphicsContext, depth_stencil_state), R<u64>(rd + field));
    W<u32>(ctx + offsetof(GraphicsContext, stencil_reference), value);
    W<u8>(ctx + offsetof(GraphicsContext, depth_stencil_changed), 1);
}
/// DrawZPass with the plain pass record at rsp + 0x860 (the slot the engine uses; read after the stage).
void ZPass(u64 rd, u64 sp, u64 list, u8 flag_0d) {
    const u64 pass = sp + offsetof(SceneStack, scratch_d[0]);
    W<u64>(pass + offsetof(DrawListPass, list), list);
    W<u32>(pass + offsetof(DrawListPass, kind), 0);
    W<u8>(pass + offsetof(DrawListPass, is_cached), 0);
    W<u8>(pass + offsetof(DrawListPass, shadow_only), flag_0d);
    W<u32>(pass + offsetof(DrawListPass, first_draw), 0);
    W<u8>(pass + offsetof(DrawListPass, skip_state), 0);
    W<u32>(pass + offsetof(DrawListPass, shadow_mask), 0);
    W<u8>(pass + offsetof(DrawListPass, keep_order), 0);
    W<u8>(pass + offsetof(DrawListPass, is_reversed), 0);
    W<u32>(pass + offsetof(DrawListPass, mode), 3);
    W<u64>(pass + offsetof(DrawListPass, view), 0);
    reinterpret_cast<Call2>(Global(At::DrawZPass))(rd, pass);
    s5_zpasses.fetch_add(1, std::memory_order_relaxed);
}
/// The engine's inline label wait, without its packet: the async work it waits for is already ahead in our graphics stream's order.
void LabelWait(u64 label) {
    const u32 low = static_cast<u32>(label) & (label > 0xffff ? 0xfffffffcu : 0xffffu);
    const u64 high = (label >> 32) & 0xffff;
    Core::Device::Stream().NoteWait(low | high << 32); // R6 census, as the InlineWait hooks
    s5_waits.fetch_add(1, std::memory_order_relaxed);
}
void Clear(u64 rd, u64 view_object, u64 color_slot) {
    std::memset(reinterpret_cast<void*>(color_slot), 0, 0x10);
    reinterpret_cast<ClearRtvFn>(Global(At::ClearRtv))(R<u64>(rd + offsetof(RenderDevice, context)), view_object, color_slot);
}
} // namespace

u64 PS4_SYSV_ABI GBufferFirst(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->rcx, sp = c->rsp;
    const u64 swapchain = R<u64>(rd + offsetof(RenderDevice, swap_chain));
    const u64 async_ctx = R<u64>(swapchain + 8ull * R<u32>(swapchain + offsetof(SwapChain, context_index)) + offsetof(SwapChain, async_contexts));
    std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, pin_row_a[0])), 0, sizeof(float) * 6);
    W<u64>(sp + offsetof(SceneStack, async_context), async_ctx);
    if (std::exchange(t_early_post.view, 0ull) == view && view != 0) {
        std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, pin_row_a[0])), t_early_post.labels, sizeof(t_early_post.labels));
        s5_async_posts.fetch_add(1, std::memory_order_relaxed);
    } else if ((R<u32>(sp + offsetof(SceneStack, debug_picture)) | R<u32>(sp + offsetof(SceneStack, no_async_filter))) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(At::PostFilterDriver))(sp + offsetof(SceneStack, pin_row_a[0]), rd, async_ctx, view, 0, R<u32>(sp + offsetof(SceneStack, no_async_filter)));
        s5_async_posts.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 object = R<u64>(view + offsetof(RenderView, output));
    const u64 env_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, object);
    const u64 env = R<u64>(env_texture), env2 = R<u64>(env_texture + offsetof(TileTargets, target_sets[1]));
    W<u64>(sp + offsetof(SceneStack, pass_value_g), env_texture);
    W<u64>(sp + offsetof(SceneStack, pass_value_f), env2);
    {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].x), 0);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].y), 0);
        W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), static_cast<float>(R<u32>(object + offsetof(ViewOutput, width))));
        W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), static_cast<float>(R<u32>(object + offsetof(ViewOutput, height))));
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
        W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
    }
    const auto velocity_target = [&] { return R<u64>(R<u64>(rd + offsetof(RenderDevice, velocity_targets) + 8ull * R<u32>(rd + offsetof(RenderDevice, velocity_index))) + offsetof(RenderTexture, target_view)); };
    const u64 depth = R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view));
    {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(ctx + offsetof(GraphicsContext, target_count), 5);
        std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), reinterpret_cast<const void*>(env + offsetof(TargetSet, target_views)), sizeof(u64) * 4);
        W<u64>(ctx + offsetof(GraphicsContext, target_views[4]), (R<u8>(env_texture + offsetof(TileTargets, setup_flags[1])) & 1) != 0 ? 0 : velocity_target());
        std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[5])), 0, sizeof(u64) * 3);
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth);
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
    }
    Clear(rd, velocity_target(), sp + offsetof(SceneStack, scratch_d[0]));
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[4]), 0x20);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOn))(rd);
    if (R<u32>(view + offsetof(RenderView, prepass_draws.count)) != 0) {
        SetDefaultRasterizer(rd);
        SetBlend(rd, offsetof(RenderDevice, blend_states));
        ZPass(rd, sp, view + offsetof(RenderView, prepass_draws), 0);
    }
    W<u64>(sp + offsetof(SceneStack, prepass_draws), view + offsetof(RenderView, prepass_draws));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    if (R<u32>(view + offsetof(RenderView, draw_lists[DrawList::main].count)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOn))(rd);
        SetDefaultRasterizer(rd);
        SetBlend(rd, offsetof(RenderDevice, blend_states[7]));
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[3]), 0x20);
        ZPass(rd, sp, view + offsetof(RenderView, draw_lists[DrawList::main]), 1);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    }
    if (R<u32>(view + offsetof(RenderView, near_batches.count)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOn))(rd);
        if (R<u32>(view + offsetof(RenderView, near_batches.count)) != 0) {
            SetDefaultRasterizer(rd);
            SetBlend(rd, offsetof(RenderDevice, blend_states));
            ZPass(rd, sp, view + offsetof(RenderView, near_batches), 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    }
    SetDefaultRasterizer(rd);
    SetBlend(rd, offsetof(RenderDevice, blend_states));
    if (const u64 label = R<u64>(sp + offsetof(SceneStack, pin_row_a[0])); label != 0) {
        LabelWait(label);
    }
    W<u64>(sp + offsetof(SceneStack, pass_value_e), env);
    Clear(rd, R<u64>(env + offsetof(TargetSet, target_views[2])), sp + offsetof(SceneStack, scratch_a[0]));
    Clear(rd, R<u64>(env + offsetof(TargetSet, target_views[3])), sp + offsetof(SceneStack, scratch_b[0]));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOn))(rd);
    const u32 velocity_on = (R<u32>(env_texture + offsetof(TileTargets, setup_flags)) & 0x100) == 0 ? 1 : 0;
    if (R<u32>(view + offsetof(RenderView, draw_lists[DrawList::main].count)) != 0) {
        reinterpret_cast<DrawGBufferFn>(Global(At::DrawGBufferPrimitives))(rd, 0, view + offsetof(RenderView, draw_lists[DrawList::main]), R<u64>(view + offsetof(RenderView, environment)), 0x20, 0, velocity_on);
        s5_gbuffer.fetch_add(1, std::memory_order_relaxed);
    }
    if (const u64 label = R<u64>(sp + offsetof(SceneStack, filter_label)); label != 0) {
        LabelWait(label);
    }
    if (R<u32>(view + offsetof(RenderView, near_batches.count)) != 0 || R<u32>(view + offsetof(RenderView, far_batches.count)) != 0) {
        Clear(rd, R<u64>(env2 + offsetof(TargetSet, target_views)), sp + offsetof(SceneStack, scratch_d[0]));
        const auto targets = [&](u64 sixth) {
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u32>(ctx + offsetof(GraphicsContext, target_count), 6);
            std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), reinterpret_cast<const void*>(env + offsetof(TargetSet, target_views)), sizeof(u64) * 4);
            W<u64>(ctx + offsetof(GraphicsContext, target_views[4]), velocity_target());
            W<u64>(ctx + offsetof(GraphicsContext, target_views[5]), sixth);
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[6])), 0, 0x10);
            W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)));
            W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        };
        targets(R<u64>(env2 + offsetof(TargetSet, target_views)));
        reinterpret_cast<DrawGBufferFn>(Global(At::DrawGBufferPrimitives))(rd, 0, view + offsetof(RenderView, near_batches), R<u64>(view + offsetof(RenderView, environment)), 0x20, 0, velocity_on);
        reinterpret_cast<DrawGBufferFn>(Global(At::DrawGBufferPrimitives))(rd, 0, view + offsetof(RenderView, far_batches), R<u64>(view + offsetof(RenderView, environment)), 0x20, 0, velocity_on);
        s5_gbuffer.fetch_add(2, std::memory_order_relaxed);
        targets(0);
    }
    c->r10 = view;
    c->rbx = rd;
    s5_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::GBufferFirstEnd);
}

u64 PS4_SYSV_ABI GBufferSecond(GuestHooks::MidContext* c) {
    const u64 view = c->r10, rd = c->rbx, sp = c->rsp;
    const auto depth = [&] { return R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)); };
    if (R<u32>(view + offsetof(RenderView, extra_vertex_batches.count)) != 0) {
        const u64 env = R<u64>(sp + offsetof(SceneStack, pass_value_e)), env_texture = R<u64>(sp + offsetof(SceneStack, pass_value_g)), env2 = R<u64>(sp + offsetof(SceneStack, pass_value_f));
        const u32 no_velocity = R<u32>(env_texture + offsetof(TileTargets, setup_flags)) & 0x100;
        const u64 velocity = no_velocity != 0 ? 0 : R<u64>(R<u64>(rd + offsetof(RenderDevice, velocity_targets) + 8ull * R<u32>(rd + offsetof(RenderDevice, velocity_index))) + offsetof(RenderTexture, target_view));
        const auto targets = [&](u64 sixth) {
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u32>(ctx + offsetof(GraphicsContext, target_count), 6);
            std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), reinterpret_cast<const void*>(env + offsetof(TargetSet, target_views)), sizeof(u64) * 4);
            W<u64>(ctx + offsetof(GraphicsContext, target_views[4]), velocity);
            W<u64>(ctx + offsetof(GraphicsContext, target_views[5]), sixth);
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[6])), 0, 0x10);
            W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth());
            W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        };
        targets(R<u64>(env2 + offsetof(TargetSet, target_views)));
        const u64 scene = R<u64>(view + offsetof(RenderView, environment));
        const auto gpu_view = [&](u64 texture) -> u64 {
            if (texture == 0) {
                return 0;
            }
            const u64 gpu = reinterpret_cast<Call2>(Global(At::RenderDataOf))(rd, texture);
            return gpu != 0 ? R<u64>(gpu + offsetof(GpuTexture, shader_view)) : 0;
        };
        const u64 t0 = gpu_view(R<u64>(scene + offsetof(ViewEnvironment, textures)));
        const u64 t1 = gpu_view(R<u64>(scene + offsetof(ViewEnvironment, textures[1])));
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[21]), t0);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[22]), t1);
        reinterpret_cast<DrawGBufferFn>(Global(At::DrawGBufferPrimitives))(rd, 1, view + offsetof(RenderView, extra_vertex_batches), R<u64>(view + offsetof(RenderView, environment)), 0x10, 0, no_velocity == 0 ? 1 : 0);
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[21])), 0, 0x10);
        targets(0);
        s6_scene_lists.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    reinterpret_cast<Call2>(Global(At::DecompressDepth))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(depth() + offsetof(GraphicsView, texture)));
    {
        const u64 current = R<u64>(rd + offsetof(RenderDevice, depth_copy)), previous = R<u64>(rd + offsetof(RenderDevice, scene_depth));
        const u64 field = R<u64>(current + offsetof(DepthTarget, has_other_texture)) != 0 ? offsetof(DepthTarget, other_texture) : offsetof(DepthTarget, texture);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::ExCsDepthCopy))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(R<u64>(current + field) + offsetof(RenderTexture, texture)),
                                                                                    R<u64>(R<u64>(previous + field) + offsetof(RenderTexture, texture)));
    }
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[4]), 0x20);
    if (R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
        const float bias = R<u32>(Global(At::ParityBit)) != 0 ? R<float>(Global(At::Number0_5_10)) : R<float>(Global(At::NumberMinus0_5_20));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::ProLodBias))(R<u64>(rd + offsetof(RenderDevice, context)), bias);
    }
    W<u64>(sp + offsetof(SceneStack, sorted_batches), view + offsetof(RenderView, sorted_batches[0]));
    if (R<u32>(view + offsetof(RenderView, sorted_batches[0].count)) != 0) {
        if (const u64 d = depth(); d != 0) {
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u32>(ctx + offsetof(GraphicsContext, target_count), 5);
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), 0, 0x40);
            W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(ctx + offsetof(GraphicsContext, depth_view), d);
            W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        }
        SetDefaultRasterizer(rd);
        SetBlend(rd, offsetof(RenderDevice, blend_states));
        ZPass(rd, sp, view + offsetof(RenderView, sorted_batches[0]), 0);
        s6_zpasses.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    reinterpret_cast<Call2>(Global(At::EnvFinish))(R<u64>(rd + offsetof(RenderDevice, depth_copy)), R<u64>(rd + offsetof(RenderDevice, context)));
    c->rbx = view;
    c->r13 = rd;
    s6_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::GBufferSecondEnd);
}

namespace {
/// A shader slot of the draw context (64-bit reference counts at + 8, released through virtual + 0x10), as the engine's inline swap.
void SetShader(u64 ctx, u64 slot, u64 shader, u8 dirty_bit) {
    const u64 old = R<u64>(ctx + slot);
    if (old == shader) {
        return;
    }
    if (old != 0 && std::atomic_ref<u64>(*reinterpret_cast<u64*>(old + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(old, offsetof(ObjectFunctions, destroy)))(old);
    }
    W<u64>(ctx + slot, shader);
    if (shader != 0) {
        std::atomic_ref<u64>(*reinterpret_cast<u64*>(shader + offsetof(GraphicsObject, references))).fetch_add(1);
    }
    W<u8>(ctx + offsetof(GraphicsContext, changed_shaders), R<u8>(ctx + offsetof(GraphicsContext, changed_shaders)) | dirty_bit);
}
} // namespace

u64 PS4_SYSV_ABI DeferredDecals(GuestHooks::MidContext* c) {
    const u64 view = c->rbx, rd = c->r13, sp = c->rsp;
    const u32 decals = R<u32>(view + offsetof(RenderView, deferred_decals.count));
    if (decals != 0) {
        s7_frames_with.fetch_add(1, std::memory_order_relaxed);
        const u64 env_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
        const u64 env = R<u64>(env_texture);
        const u32 targets = R<u32>(env + offsetof(TargetSet, count));
        if (targets >= 9) {
            return 0; // the engine's assert path (OMSetRenderTargets)
        }
        const u32 first = R<u32>(rd + offsetof(RenderDevice, decal_vertex_count));
        if (R<u8>(Global(At::CubeGuard)) == 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(At::GuardAcquire))(Global(At::CubeGuard)) != 0) {
            std::memcpy(reinterpret_cast<void*>(Global(At::CubeCorners)), reinterpret_cast<const void*>(Global(At::CubeCornerSource)), 0x80);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::GuardRelease))(Global(At::CubeGuard));
        }
        const s32 mapped = reinterpret_cast<MapFn>(Global(At::DeviceContextMap))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, light_volume_vertices)), 0, first != 0 ? 5 : 4, 0, 0, sp + offsetof(SceneStack, scratch_d[0]));
        if (mapped >= 0) {
            const u64 out = R<u64>(sp + offsetof(SceneStack, scratch_d[0])) + sizeof(Float4) * first;
            if (out != 0) {
                for (u32 k = 0; k < 36; ++k) {
                    const s64 index = R<s32>(Global(At::CubeIndices) + 4ull * k);
                    std::memcpy(reinterpret_cast<void*>(out + sizeof(Float4) * k), reinterpret_cast<const void*>(Global(At::CubeCorners) + sizeof(Float4) * index), sizeof(Float4));
                }
                W<u32>(rd + offsetof(RenderDevice, decal_vertex_count), R<u32>(rd + offsetof(RenderDevice, decal_vertex_count)) + 0x24);
            }
        }
        u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(ctx + offsetof(GraphicsContext, target_count), targets);
        std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), reinterpret_cast<const void*>(env + offsetof(TargetSet, target_views)), 8ull * targets);
        std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views) + 8ull * targets), 0, 8ull * (8 - targets));
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)));
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
            W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
            W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[7]), 0x20);
        ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[21]), R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)));
        W<u64>(ctx + offsetof(GraphicsContext, vertex_buffers), R<u64>(rd + offsetof(RenderDevice, light_volume_vertices)));
        W<u32>(ctx + offsetof(GraphicsContext, vertex_strides), 0x10);
        W<u32>(ctx + offsetof(GraphicsContext, vertex_offsets), 0);
        W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
        if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != 4) {
            W<u32>(ctx + offsetof(GraphicsContext, topology), 4);
            W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
        }
        SetShader(ctx, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[63].shader)), 1);
        u32 blend = 0xffffffffu, pixel = 0xffffffffu;
        for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, deferred_decals.count)); ++i) {
            const u64 decal = R<u64>(R<u64>(view + offsetof(RenderView, deferred_decals.data)) + 8ull * i);
            const u64 object = reinterpret_cast<u64(PS4_SYSV_ABI*)(u32)>(Global(At::DecalObject))(R<u32>(decal));
            if (object == 0 || R<u64>(object + offsetof(DecalMaterial, textures)) == 0) {
                s7_no_textures.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u32 mode = R<u32>(object + offsetof(DecalMaterial, blend_mode));
            const u32 b = mode == 2 ? 3 : (mode == 3 ? 4 : 2);
            if (blend != b) {
                blend = b;
                SetBlend(rd, offsetof(RenderDevice, blend_states) + 8ull * b);
            }
            const u32 ps = (R<u32>(object + offsetof(DecalMaterial, shader_flags)) & 1) + (b == 2 ? 2 : 0) + 0x40;
            if (pixel != ps) {
                SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + sizeof(ShaderSlot) * ps + offsetof(RenderDevice, pixel_shaders)), 2);
                pixel = ps;
            }
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, decal_constants.matrices[2])), reinterpret_cast<const void*>(decal + offsetof(DeferredDecal, matrices[2])), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, decal_constants)), reinterpret_cast<const void*>(decal + offsetof(DeferredDecal, matrices)), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, decal_constants.matrices[1])), reinterpret_cast<const void*>(decal + offsetof(DeferredDecal, matrices[1])), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, decal_constants.matrices[3])), reinterpret_cast<const void*>(decal + offsetof(DeferredDecal, matrices[3])), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, decal_constants.rows)), reinterpret_cast<const void*>(decal + offsetof(DeferredDecal, rows)), 0x10);
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, decal_constants.rows[1])), reinterpret_cast<const void*>(decal + offsetof(DeferredDecal, rows[1])), 0x10);
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, decal_constants.rows[2])), reinterpret_cast<const void*>(decal + offsetof(DeferredDecal, rows[2])), 0x10);
            const u64 dc = R<u64>(rd + offsetof(RenderDevice, context));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(dc, offsetof(ContextFunctions, update_buffer)))(dc, R<u64>(rd + offsetof(RenderDevice, decal_constant_buffer)), 0, 0, rd + offsetof(RenderDevice, decal_constants), 0, 0);
            reinterpret_cast<Call2>(Global(At::DecalTextures))(R<u64>(rd + offsetof(RenderDevice, context)), object);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), 0x24, first);
            s7_decals.fetch_add(1, std::memory_order_relaxed);
        }
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(GraphicsContext::pixel_shader_views));
    }
    c->r9 = view;
    c->r13 = rd;
    s7_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::DeferredDecalsEnd);
}

namespace {
bool S8VerifyOn() {
    static const bool on = Core::Diag::Text("TLG_VKB_RS_VERIFY", "").find("s8") != std::string_view::npos;
    return on;
}
struct Mat4 {
    float m[4][4];
};
Mat4 LoadMat(u64 address) {
    Mat4 r;
    std::memcpy(r.m, reinterpret_cast<const void*>(address), sizeof(r.m));
    return r;
}
/// Row-major float product, each dot product summed in k order (the engine's vmulss / vaddss chains).
Mat4 Mul(const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            float acc = a.m[i][0] * b.m[0][j];
            acc = acc + a.m[i][1] * b.m[1][j];
            acc = acc + a.m[i][2] * b.m[2][j];
            acc = acc + a.m[i][3] * b.m[3][j];
            r.m[i][j] = acc;
        }
    }
    return r;
}
Mat4 Identity() {
    Mat4 r{};
    for (int i = 0; i < 4; ++i) {
        r.m[i][i] = 1.0f;
    }
    return r;
}
/// The inverse of a rigid row-vector transform (rotation rows 0-2, translation row 3).
Mat4 RigidInverse(const Mat4& v) {
    Mat4 r = Identity();
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r.m[i][j] = v.m[j][i];
        }
    }
    for (int j = 0; j < 3; ++j) {
        r.m[3][j] = -((v.m[3][0] * v.m[j][0] + v.m[3][1] * v.m[j][1]) + v.m[3][2] * v.m[j][2]);
    }
    return r;
}
/// The general inverse (in double, rounded), identity when |det| <= 1e-5 (the engine's guard Epsilon).
Mat4 GuardedInverse(const Mat4& a) {
    Vec4 rows[4];
    for (int i = 0; i < 4; ++i) {
        rows[i] = {a.m[i][0], a.m[i][1], a.m[i][2], a.m[i][3]};
    }
    Mat4 r;
    if (!Inverse(rows, R<float>(Global(At::Epsilon)), &r.m[0][0])) {
        return Identity();
    }
    return r;
}

/// The block render device + 0x2e20 (0x350 bytes) into `block`; `cascades` from view + 0xa49.
void BuildCascadeBlock(u64 view, u8* block) {
    const u32 cascades = std::min<u32>(R<u8>(view + offsetof(RenderView, cascade_count)), 4);
    const Mat4 inverse_projection = GuardedInverse(LoadMat(view + offsetof(RenderView, projection)));
    const Mat4 inverse_view = RigidInverse(LoadMat(view));
    for (u32 i = 0; i < cascades; ++i) {
        const u64 cv = R<u64>(view + offsetof(RenderView, cascade_views[0]) + 8ull * i);
        std::memcpy(block + offsetof(CascadeConstants, cascade_matrices) + sizeof(Matrix) * i, reinterpret_cast<const void*>(cv + offsetof(RenderView, view_projection)), sizeof(Matrix));
        const Mat4 c0 = LoadMat(cv), pc = LoadMat(cv + offsetof(RenderView, projection));
        const Mat4 camera_to_cascade = Mul(Mul(inverse_projection, Mul(inverse_view, c0)), pc);
        std::memcpy(block + offsetof(CascadeConstants, camera_to_cascade) + sizeof(Matrix) * i, camera_to_cascade.m, sizeof(Matrix));
        Vec4 rows[4];
        for (int k = 0; k < 4; ++k) {
            rows[k] = {pc.m[k][0], pc.m[k][1], pc.m[k][2], pc.m[k][3]};
        }
        Mat4 inverse_pc;
        const Mat4 back = Inverse(rows, R<float>(Global(At::Epsilon)), &inverse_pc.m[0][0]) ? Mul(inverse_pc, RigidInverse(c0)) : Identity();
        std::memcpy(block + offsetof(CascadeConstants, cascade_to_camera) + sizeof(Matrix) * i, back.m, sizeof(Matrix));
    }
    const u64 b = reinterpret_cast<u64>(block);
    std::memcpy(block + offsetof(CascadeConstants, splits), reinterpret_cast<const void*>(view + offsetof(RenderView, cascades.splits)), 0x10);
    const float lod = R<float>(view + offsetof(RenderView, sun.lod_value));
    W<float>(b + offsetof(CascadeConstants, lod_steps[0]), lod * R<float>(view + offsetof(RenderView, cascades.look[0])));
    W<float>(b + offsetof(CascadeConstants, lod_steps[1]), lod * R<float>(view + offsetof(RenderView, cascades.look[4])));
    W<float>(b + offsetof(CascadeConstants, lod_steps[2]), lod * R<float>(view + offsetof(RenderView, cascades.look[8])));
    W<u32>(b + offsetof(CascadeConstants, lod_word), R<u32>(view + offsetof(RenderView, cascades.look[0xc])));
    std::memcpy(block + offsetof(CascadeConstants, lod_row[0]), reinterpret_cast<const void*>(view + offsetof(RenderView, cascades.look[0x10])), 0x10);
    const float size = static_cast<float>(Core::NativeSceneCull::ShadowFilterSize(R<u32>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, small_targets[1].shadow_map_size))));
    W<float>(b + offsetof(CascadeConstants, filter_size), size);
    W<float>(b + offsetof(CascadeConstants, inverse_filter_size), R<float>(Global(At::ShadowClearDepth)) / size);
    W<u32>(b + offsetof(CascadeConstants, sun_word), R<u32>(view + offsetof(RenderView, sun.shader_word)));
    W<u32>(b + offsetof(CascadeConstants, zero_after_sun_word), 0);
    W<u32>(b + offsetof(CascadeConstants, cascade_count), R<u8>(view + offsetof(RenderView, cascade_count)));
    W<u64>(b + offsetof(CascadeConstants, zeros[0]), 0);
    W<u32>(b + offsetof(CascadeConstants, zeros[2]), 0);
}

std::atomic<u64> s8_frames{0}, s8v_frames{0}, s8v_words{0}, s8v_exact{0}, s8v_close{0}, s8v_differ{0};
std::atomic<u32> s8v_max_error_e9{0};
thread_local u8 t_s8_ours[sizeof(CascadeConstants)];
thread_local bool t_s8_armed = false;

bool S8DumpOn() {
    static const bool on = Core::Diag::Text("TLG_VKB_RS_DUMP", "").find("s8") != std::string_view::npos;
    return on;
}
/// one sample in the study file: a head, the view, up to four cascade views, the finished constants
constexpr u32 SampleHeadBytes = 0x10, SampleViewBytes = 0xc00, SampleCascadeBytes = 0x100;
struct S8Dump {
    std::vector<u8> sample;
    bool armed{false};
    u32 written{0};
    u64 seen{0};
};
S8Dump t_s8d;
} // namespace

u64 PS4_SYSV_ABI CascadeConstantsStart(GuestHooks::MidContext* c) {
    if (!S8DumpOn()) {
        const u64 view = c->r9, rd = c->r13, sp = c->rsp;
        W<u8>(sp + offsetof(SceneStack, has_late_draws), R<u32>(view + offsetof(RenderView, draw_lists[DrawList::late_transparent].count)) != 0 || R<u32>(view + offsetof(RenderView, late_draws.count)) != 0 ? 1 : 0);
        if (S8VerifyOn()) {
            if (R<u8>(view + offsetof(RenderView, cascade_count)) != 0) {
                std::memset(t_s8_ours, 0, sizeof(t_s8_ours));
                BuildCascadeBlock(view, t_s8_ours);
                t_s8_armed = true;
            }
            return 0;
        }
        if (R<u8>(view + offsetof(RenderView, cascade_count)) == 0) {
            std::memset(reinterpret_cast<void*>(rd + offsetof(RenderDevice, cascade_constants.cascade_count)), 0, 0x10);
        } else {
            BuildCascadeBlock(view, reinterpret_cast<u8*>(rd + offsetof(RenderDevice, cascade_constants)));
        }
        W<u64>(sp + offsetof(SceneStack, view), view);
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, R<u64>(rd + offsetof(RenderDevice, cascade_constant_buffer)), 0, 0, rd + offsetof(RenderDevice, cascade_constants), 0, 0);
        c->r13 = rd;
        s8_frames.fetch_add(1, std::memory_order_relaxed);
        return Global(At::CascadeConstantsStart);
    }
    if (!S8DumpOn() || t_s8d.written >= 24) {
        return 0;
    }
    const u64 view = c->r9;
    if (++t_s8d.seen % 97 != 0 || R<u8>(view + offsetof(RenderView, cascade_count)) == 0) {
        return 0;
    }
    auto& v = t_s8d.sample;
    v.assign(SampleHeadBytes + SampleViewBytes + 4 * SampleCascadeBytes + sizeof(CascadeConstants), 0);
    W<u32>(reinterpret_cast<u64>(v.data()), R<u8>(view + offsetof(RenderView, cascade_count)));
    W<u32>(ItemAt<u32>(reinterpret_cast<u64>(v.data()), 1), R<u32>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, small_targets[1].shadow_map_size)));
    std::memcpy(v.data() + SampleHeadBytes, reinterpret_cast<const void*>(view), SampleViewBytes);
    for (u32 i = 0; i < 4 && i < R<u8>(view + offsetof(RenderView, cascade_count)); ++i) {
        std::memcpy(v.data() + SampleHeadBytes + SampleViewBytes + SampleCascadeBytes * i, reinterpret_cast<const void*>(R<u64>(view + offsetof(RenderView, cascade_views[0]) + 8ull * i)), SampleCascadeBytes);
    }
    t_s8d.armed = true;
    return 0;
}

u64 PS4_SYSV_ABI CascadeConstantsEnd(GuestHooks::MidContext* c) {
    if (t_s8_armed) {
        t_s8_armed = false;
        const u8* engine = reinterpret_cast<const u8*>(c->r13 + offsetof(RenderDevice, cascade_constants));
        const u32 cascades = std::min<u32>(R<u8>(R<u64>(c->rsp + offsetof(SceneStack, view)) + offsetof(RenderView, cascade_count)), 4);
        s8v_frames.fetch_add(1, std::memory_order_relaxed);
        for (u32 w = 0; w < sizeof(CascadeConstants); w += 4) {
            constexpr u32 forward = offsetof(CascadeConstants, camera_to_cascade), splits = offsetof(CascadeConstants, splits), back = offsetof(CascadeConstants, cascade_to_camera);
            const u32 region = w < forward ? w / u32{sizeof(Matrix)} : (w < splits ? (w - forward) / u32{sizeof(Matrix)} : (w < back ? 0 : (w - back) / u32{sizeof(Matrix)}));
            if (w < splits || w >= back ? region >= cascades : false) {
                continue; // matrices of cascades that do not exist: old contents
            }
            s8v_words.fetch_add(1, std::memory_order_relaxed);
            u32 a, b;
            std::memcpy(&a, engine + w, 4);
            std::memcpy(&b, t_s8_ours + w, 4);
            if (a == b) {
                s8v_exact.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            float fa, fb;
            std::memcpy(&fa, &a, 4);
            std::memcpy(&fb, &b, 4);
            const double error = std::fabs(static_cast<double>(fa) - fb) / std::max(1.0, std::fabs(static_cast<double>(fa)));
            u32 e9 = static_cast<u32>(std::min(4.0e9, error * 1e9));
            u32 seen = s8v_max_error_e9.load();
            while (e9 > seen && !s8v_max_error_e9.compare_exchange_weak(seen, e9)) {
            }
            (error <= 1e-5 ? s8v_close : s8v_differ).fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!t_s8d.armed) {
        return 0;
    }
    t_s8d.armed = false;
    auto& v = t_s8d.sample;
    std::memcpy(v.data() + SampleHeadBytes + SampleViewBytes + 4 * SampleCascadeBytes, reinterpret_cast<const void*>(c->r13 + offsetof(RenderDevice, cascade_constants)), sizeof(CascadeConstants));
    if (FILE* f = std::fopen("log/s8_dump.bin", t_s8d.written == 0 ? "wb" : "ab")) {
        std::fwrite(v.data(), 1, v.size(), f);
        std::fclose(f);
        ++t_s8d.written;
    }
    return 0;
}

u64 PS4_SYSV_ABI AsyncLabel(GuestHooks::MidContext* c) {
    CascadeConstantsEnd(c); // S8's verify / study end sits at this address
    const u64 rd = c->r13, sp = c->rsp;
    const u64 async_ctx = R<u64>(sp + offsetof(SceneStack, async_context));
    const u64 wait = Vcall(async_ctx, offsetof(ContextFunctions, wait_for_label));
    const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, frame_memory)), 8, 0x40);
    W<u64>(label, 0x11);
    NativeDraw::GraphicsLabelFence(label & 0xfffffffff8ull);
    W<u64>(sp + offsetof(SceneStack, render_device), rd);
    reinterpret_cast<Call2>(wait)(async_ctx, label);
    c->r13 = async_ctx;
    s9_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::AsyncLabelEnd);
}

namespace {
using Update7 = void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32);
Core::Trims::Tally constants_direct{0}, constants_not_plain{0}, constants_checked{0}, constants_different{0}, constants_source_moved{0}, constants_as_before{0};
/// (test, with FlatCheck) how often a buffer is handed the bytes it was handed the last time: what a skip could leave out
void NoteSameAsBefore(u64 buffer, u64 source) {
    static std::mutex m;
    static std::unordered_map<u64, std::vector<u8>> last;
    const std::scoped_lock lock{m};
    std::vector<u8>& before = last[buffer];
    const u32 size = R<u32>(buffer + offsetof(ConstantBuffer, byte_count));
    const u8* now = reinterpret_cast<const u8*>(source);
    if (before.size() == size && std::memcmp(before.data(), now, size) == 0) {
        constants_as_before.fetch_add(1);
    } else {
        before.assign(now, now + size);
    }
}
/// (TLG_TRIMS 2048) What the compute context's UpdateSubresource (JsComputeContext) does with a whole plain dynamic constant buffer on a context that takes its memory from the frame
/// allocator: a new block, the bytes, the buffer's descriptor words, its version number. False: another kind of buffer or context, the virtual call does it.
bool ConstantsDirect(u64 ctx, u64 buffer, u64 source) {
    if (buffer == 0 || Vcall(ctx, offsetof(ContextFunctions, update_buffer)) != Global(At::ComputeUpdateSubresource) || R<u32>(buffer + offsetof(ConstantBuffer, usage)) != 1 ||
        (R<u8>(buffer + offsetof(ConstantBuffer, access_flags)) & 4) == 0 ||
        R<u8>(ctx + offsetof(AsyncContext, constants_in_frame_memory)) == 0) {
        return false; // (without constants_in_frame_memory the block is taken inside the command buffer: the engine's)
    }
    const u32 size = R<u32>(buffer + offsetof(ConstantBuffer, byte_count));
    if (size == 0 || size >= 4096) {
        return false; // (a copy of a page or more also tells the tracker of GPU data: guest_memcpy)
    }
    W<u32>(buffer + offsetof(ConstantBuffer, updated_frame), R<u32>(ctx + offsetof(AsyncContext, frame_stamp)));
    const u64 system = R<u64>(Global(At::GraphicsLibraryDevice));
    // (TLG_TRIMS 4096) The frame ring is write-combined card memory, and a locked instruction waits until every store to it has left the processor. So the version number is taken
    // before the copy, not after it, and the block starts on a whole line of 64 bytes (no half line to send at the front). Same bytes, same words.
    const bool copies = Core::Trims::On(Core::Trims::Copies);
    std::atomic_ref<u64> versions{*reinterpret_cast<u64*>(system + offsetof(GraphicsDevice, constant_buffer_version))};
    const u64 early = copies ? versions.fetch_add(1) : 0;
    // (through the engine's entry: the hook there keeps the allocator's lock)
    const u64 place = Core::NativeDraw::NewConstantPlace(buffer, size);
    const u64 block = place != 0 ? place : reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(system + offsetof(GraphicsDevice, frame_memory)), size, copies ? 0x40 : 0x10);
    std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(source), size);
    W<u32>(buffer + offsetof(ConstantBuffer, address_low), static_cast<u32>(block));
    W<u32>(buffer + offsetof(ConstantBuffer, address_high), (static_cast<u32>(block >> 32) & 0xfff) | 0x100000);
    W<u32>(buffer + offsetof(ConstantBuffer, format_word), 0x20077fac);
    W<u32>(buffer + offsetof(ConstantBuffer, entry_count), (size + 0xf) >> 4);
    W<u64>(buffer + offsetof(ConstantBuffer, version), copies ? early : versions.fetch_add(1));
    return true;
}
/// (test, with FlatCheck) after ConstantsDirect: the engine's own function writes the same buffer again (its result stays) and the two are compared
void CheckConstants(u64 ctx, u64 buffer, u64 source) {
    static const u64 original = Core::GuestHooks::OriginalEntry("ComputeUpdateSubresource"); // (the function itself: the hook would write it our way again)
    if (original == 0) {
        return;
    }
    NoteSameAsBefore(buffer, source);
    const auto block_of = [&] { return u64{R<u32>(buffer + offsetof(ConstantBuffer, address_low))} | (u64{R<u32>(buffer + offsetof(ConstantBuffer, address_high)) & 0xfffu} << 32); };
    const u64 ours = block_of();
    const std::array<u32, 3> words{R<u32>(buffer + offsetof(ConstantBuffer, updated_frame)), R<u32>(buffer + offsetof(ConstantBuffer, entry_count)),
                                   R<u32>(buffer + offsetof(ConstantBuffer, format_word))};
    const u64 version = R<u64>(buffer + offsetof(ConstantBuffer, version));
    const u32 high = R<u32>(buffer + offsetof(ConstantBuffer, address_high)) & ~0xfffu, size = R<u32>(buffer + offsetof(ConstantBuffer, byte_count));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32)>(original)(ctx, buffer, 0, 0, source, 0);
    const u64 theirs = block_of();
    const bool same = words == std::array<u32, 3>{R<u32>(buffer + offsetof(ConstantBuffer, updated_frame)), R<u32>(buffer + offsetof(ConstantBuffer, entry_count)),
                                                   R<u32>(buffer + offsetof(ConstantBuffer, format_word))} &&
                      (R<u32>(buffer + offsetof(ConstantBuffer, address_high)) & ~0xfffu) == high && R<u64>(buffer + offsetof(ConstantBuffer, version)) > version && ours != theirs && std::memcmp(reinterpret_cast<const void*>(ours), reinterpret_cast<const void*>(theirs), size) == 0;
    constants_checked.fetch_add(1);
    if (!same && std::memcmp(reinterpret_cast<const void*>(ours), reinterpret_cast<const void*>(source), size) != 0) {
        constants_source_moved.fetch_add(1); // (the game itself wrote the source between the two copies: neither of them is wrong)
    } else if (!same) {
        constants_different.fetch_add(1);
        LOG_ERROR(Render_Vulkan, "direct constants: {} bytes, block {:#x} against {:#x}, words {:#x} {:#x} {:#x} against {:#x} {:#x} {:#x}, + 0x64 {:#x} against {:#x}, version {} then {}", size, ours,
                  theirs, words[0], words[1], words[2], R<u32>(buffer + offsetof(ConstantBuffer, updated_frame)),
                  R<u32>(buffer + offsetof(ConstantBuffer, entry_count)), R<u32>(buffer + offsetof(ConstantBuffer, format_word)), high,
                  R<u32>(buffer + offsetof(ConstantBuffer, address_high)) & ~0xfffu, version, R<u64>(buffer + offsetof(ConstantBuffer, version)));
    }
}
} // namespace
bool PlainConstantsWrite(u64 ctx, u64 buffer, u64 source) {
    if (!ConstantsDirect(ctx, buffer, source)) {
        constants_not_plain.fetch_add(1);
        return false;
    }
    constants_direct.fetch_add(1);
    if (Core::Trims::On(Core::Trims::FlatCheck)) {
        CheckConstants(ctx, buffer, source);
    }
    return true;
}
namespace {
/// The draw context's UpdateSubresource (virtual + 0xd0) of a whole buffer from `source`.
void UpdateBuffer(u64 ctx, u64 buffer, u64 source) {
    if (!Core::Trims::On(Core::Trims::DirectConstants) || !PlainConstantsWrite(ctx, buffer, source)) {
        reinterpret_cast<Update7>(Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, buffer, 0, 0, source, 0, 0);
    }
    Core::Device::ParticleConstants::Note(buffer, source);
}
/// An engine growable array {ptr, u32 count, u32 capacity, u32 allocator id} of 8-byte items: append `value` with the engine's growth (count + count / 2 + 1, the step at
/// most 0x80000, at most 0x1fffffff items) through its allocator table Allocators (virtual + 0x20 alloc, + 0x28 realloc; a block's allocator id at block - 0x10 >> 16).
void EngineArrayPush(u64 array, u64 value) {
    const u32 count = R<u32>(array + offsetof(GameArray, count)), capacity = R<u32>(array + offsetof(GameArray, capacity));
    const u32 wanted = count + 1;
    W<u32>(array + offsetof(GameArray, count), wanted);
    u64 items = R<u64>(array);
    if (wanted > capacity) {
        u32 step = (wanted >> 1) + 1;
        step = step >= 0x80000 ? 0x80000 : step;
        u32 grown = step + wanted;
        grown = grown >= 0x1fffffff ? 0x1fffffff : grown;
        W<u32>(array + offsetof(GameArray, capacity), grown);
        if (items == 0) {
            const u64 allocator = NativeGuest::AllocatorAt(R<u32>(array + offsetof(GameArray, allocator)));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, static_cast<u64>(grown) << 3, 8, 1);
        } else {
            const u64 allocator = NativeGuest::AllocatorOf(items);
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, items, static_cast<u64>(grown) << 3, 8, 1);
        }
        W<u64>(array, items);
    }
    W<u64>(items + 8ull * count, value);
}
} // namespace

u64 PS4_SYSV_ABI ParticleSetup(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, async_ctx = c->r13;
    const u64 frame = R<u64>(sp + offsetof(SceneStack, frame)), rd = R<u64>(sp + offsetof(SceneStack, render_device)), view = R<u64>(sp + offsetof(SceneStack, view));
    if (R<u64>(view + offsetof(RenderView, camera)) == 0) {
        return 0; // the engine reads the camera object without a check
    }
    const auto skip = [&] {
        c->r13 = async_ctx;
        s10a_frames.fetch_add(1, std::memory_order_relaxed);
        return Global(At::ParticleSetupEnd);
    };
    const bool no_sim = t_extra_image && Core::TestDelay::ExtraS10() == 2; // extra frames: the uploads and bindings, no simulation step
    if (t_extra_image && Core::TestDelay::ExtraS10() == 0) { // decoupling stage 1: the particles are simulated once a tick (by its first image)
        c_s10_extra_skipped.fetch_add(1, std::memory_order_relaxed);
        return skip();
    }
    const u64 buffers = R<u64>(frame + offsetof(FrameData, particle_buffers));
    if (buffers == 0) {
        return skip();
    }
    u64 texture = R<u64>(buffers + offsetof(MeshBuffer, holder));
    if (texture == 0) {
        texture = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(MeshBufferHolder));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::LightBufferConstruct))(texture);
        W<u64>(texture, Global(At::BufferHolderFunctions));
        W<u64>(texture + offsetof(MeshBufferHolder, buffers), 0);
        reinterpret_cast<Call2>(Global(At::SetBufferHolder))(texture, buffers);
        W<u64>(buffers + offsetof(MeshBuffer, holder), texture);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::MakeBufferHolder))(texture, R<u64>(rd + offsetof(RenderDevice, context)), buffers, 0);
    }
    u64 index = 0;
    const u64 index_buffer = R<u64>(frame + offsetof(FrameData, particle_index_buffer));
    if (index_buffer != 0) {
        index = R<u64>(index_buffer + offsetof(ParticleIndexBuffer, gpu_buffer));
        if (index == 0) {
            index = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(GpuBuffer));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::LightBufferConstruct))(index);
            W<u64>(index, Global(At::ParticleIndexHolderFunctions));
            std::memset(reinterpret_cast<void*>(index + offsetof(GpuBuffer, buffer)), 0, offsetof(GpuBuffer, stride) - offsetof(GpuBuffer, buffer));
            W<u32>(index + offsetof(GpuBuffer, stride), 0);
            if (reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32)>(Global(At::CreateRenderObject))(index, index_buffer, 8, 1, 0, 0) == 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(index, offsetof(ObjectFunctions, destroy_and_free)))(index);
                index = 0;
            } else {
                W<u64>(index_buffer + offsetof(ParticleIndexBuffer, gpu_buffer), index);
            }
        }
    }
    if (texture == 0) {
        return skip();
    }
    const u64 work = R<u64>(texture + offsetof(MeshBufferHolder, buffers));
    if (R<u64>(work + offsetof(GpuBuffers, index_object)) != 0) {
        return skip();
    }
    const u64 none = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object);
    const auto entry = [&](u32 k) {
        const u64 e = R<u64>(R<u64>(work + offsetof(GpuBuffers, streams)) + 8ull * k);
        return R<u64>((e != R<u64>(none) ? e : 0) + offsetof(GpuBufferObject, buffer));
    };
    for (u32 k = 5; k <= 9; ++k) {
        W<u64>(sp + offsetof(SceneStack, scratch_d[0]) + 8ull * (k - 5), R<u64>(entry(k) + offsetof(GpuBuffer, write_view)));
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_write_views)))(async_ctx, 0, 5, sp + offsetof(SceneStack, scratch_d[0]), 0);
    for (u32 k = 0; k < 5; ++k) {
        W<u64>(sp + offsetof(SceneStack, scratch_a[0]) + 8ull * k, R<u64>(entry(k) + offsetof(GpuBuffer, input_view)));
    }
    W<u64>(sp + offsetof(SceneStack, scratch_a[0xa]), index != 0 ? R<u64>(index + offsetof(GpuBuffer, input_view)) : 0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_shader_views)))(async_ctx, 0, 6, sp + offsetof(SceneStack, scratch_a[0]));
    W<u64>(sp + offsetof(SceneStack, scratch_d[0xa]), R<u64>(R<u64>(R<u64>(work + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, write_view)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_write_views)))(async_ctx, 0, 6, sp + offsetof(SceneStack, scratch_d[0]), 0);
    const auto bind_globals = [&] {
        W<u64>(sp + offsetof(SceneStack, scratch_b[0]), R<u64>(rd + offsetof(RenderDevice, fur_layer_buffer)));
        W<u64>(sp + offsetof(SceneStack, scratch_b[2]), R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_constant_buffers)))(async_ctx, 0xc, 2, sp + offsetof(SceneStack, scratch_b[0]));
    };
    if (R<s32>(view + offsetof(RenderView, paused_index)) == -1) {
        if (const u32 count = R<u32>(frame + offsetof(FrameData, particle_count)); count != 0) {
            bind_globals();
            W<u32>(rd + offsetof(RenderDevice, volume_count), count);
            W<u64>(rd + offsetof(RenderDevice, particle_live_count), 0);
            W<u32>(rd + offsetof(RenderDevice, particle_zero_at_end), 0);
            UpdateBuffer(async_ctx, R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer)), rd + VolumeConstantsStart);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, set_compute_shader)))(async_ctx, R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, compute_shaders[131].shader)), 0, 0);
            if (!no_sim) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, dispatch)))(async_ctx, (count + 0x3f) >> 6, 1, 1);
            }
            s10a_simulations.fetch_add(1, std::memory_order_relaxed);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(async_ctx, offsetof(ContextFunctions, wait_for_dispatches)))(async_ctx);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, set_compute_shader)))(async_ctx, 0, 0, 0);
    }
    {
        const u64 camera = R<u64>(view + offsetof(RenderView, camera));
        if (R<u32>(camera + offsetof(ViewCamera, references)) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(camera + offsetof(ViewCamera, references))).fetch_add(1);
        }
        const float near_plane = R<float>(camera + offsetof(ViewCamera, near_plane)), far_plane = R<float>(camera + offsetof(ViewCamera, far_plane));
        for (u32 row = 0; row < 3; ++row) {
            W<u64>(rd + offsetof(RenderDevice, volume_camera_rows[0]) + sizeof(Float4) * row, R<u64>(camera + offsetof(ViewCamera, world_matrix[0]) + sizeof(Float4) * row));
            W<u32>(rd + offsetof(RenderDevice, volume_camera_rows[0].z) + sizeof(Float4) * row, R<u32>(camera + offsetof(ViewCamera, world_matrix[2]) + sizeof(Float4) * row));
            W<u32>(rd + offsetof(RenderDevice, volume_camera_rows[0].w) + sizeof(Float4) * row, 0x3f800000);
        }
        W<float>(rd + offsetof(RenderDevice, volume_near_plane), near_plane);
        W<float>(rd + offsetof(RenderDevice, volume_far_plane), far_plane);
        W<float>(rd + offsetof(RenderDevice, volume_inverse_near), R<float>(Global(At::ShadowClearDepth)) / near_plane);
        W<float>(rd + offsetof(RenderDevice, volume_depth_scale), (near_plane - far_plane) / (far_plane * near_plane));
        std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, volume_view_matrix)), reinterpret_cast<const void*>(view + offsetof(RenderView, camera_matrix)), 0x40);
        ReleaseRef32(camera);
    }
    bind_globals();
    const u64 groups = R<u64>(frame + offsetof(FrameData, particle_groups));
    W<u64>(sp + offsetof(SceneStack, pass_value_g), groups);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::PublishParticleGroups))(groups);
    // (TLG_TRIMS 1024) the next groups and their emitters are fetched while this one is worked on: the loops mostly wait for memory
    const bool ahead = Core::Trims::On(Core::Trims::Ahead);
    const auto fetch = [](u64 address) { _mm_prefetch(reinterpret_cast<const char*>(address), _MM_HINT_T0); };
    for (u32 i = 0; i < R<u32>(groups + offsetof(GameArray, count)); ++i) {
        if (ahead) {
            const u32 n = R<u32>(groups + offsetof(GameArray, count));
            if (i + 4 < n) {
                fetch(R<u64>(R<u64>(groups) + sizeof(ParticleGroupSlot) * (i + 4)) + offsetof(ParticleGroup, emitter));
            }
            if (i + 2 < n) {
                const u64 next = R<u64>(R<u64>(R<u64>(groups) + sizeof(ParticleGroupSlot) * (i + 2)) + offsetof(ParticleGroup, emitter));
                for (u64 line = 0; line < 0x240; line += 0x40) {
                    fetch(next + line);
                }
            }
        }
        const u64 emitter = R<u64>(R<u64>(R<u64>(groups) + sizeof(ParticleGroupSlot) * i) + offsetof(ParticleGroup, emitter));
        if (R<s32>(view + offsetof(RenderView, paused_index)) != -1) {
            W<u32>(emitter + offsetof(ParticleEmitter, step_constants[1]), 0);
        }
        const u32 indices = index_buffer != 0 ? R<u32>(index_buffer + offsetof(ParticleIndexBuffer, index_count)) : 0;
        UpdateBuffer(async_ctx, R<u64>(emitter + offsetof(ParticleEmitter, constant_buffer)), emitter + offsetof(ParticleEmitter, constants));
        W<u32>(emitter + offsetof(ParticleEmitter, constants_changed), 0);
        UpdateBuffer(async_ctx, R<u64>(emitter + offsetof(ParticleEmitter, step_constant_buffer)), emitter + offsetof(ParticleEmitter, step_constants));
        W<u32>(emitter + offsetof(ParticleEmitter, step_constants_changed), 0);
        if ((R<u32>(emitter + offsetof(ParticleEmitter, shader_key)) & 1) != 0) {
            W<float>(emitter + offsetof(ParticleEmitter, mesh_constants[7]), static_cast<float>(indices));
            UpdateBuffer(async_ctx, R<u64>(emitter + offsetof(ParticleEmitter, mesh_constant_buffer)), emitter + offsetof(ParticleEmitter, mesh_constants));
            W<u32>(emitter + offsetof(ParticleEmitter, mesh_constants_changed), 0);
        }
        if ((R<u32>(emitter + offsetof(ParticleEmitter, shader_key)) & 8) != 0) {
            UpdateBuffer(async_ctx, R<u64>(emitter + offsetof(ParticleEmitter, extra_constant_buffer)), emitter + offsetof(ParticleEmitter, extra_constants));
            W<u32>(emitter + offsetof(ParticleEmitter, extra_constants_changed), 0);
        }
        if ((R<u32>(emitter + offsetof(ParticleEmitter, shader_key)) & 0x10) != 0) {
            UpdateBuffer(async_ctx, R<u64>(emitter + offsetof(ParticleEmitter, other_extra_constant_buffer)), emitter + offsetof(ParticleEmitter, other_extra_constants));
            W<u32>(emitter + offsetof(ParticleEmitter, extra_constants_changed), 0); // the engine's word (not + 0x210)
        }
        s10a_emitters.fetch_add(1, std::memory_order_relaxed);
    }
    // the simulation of each group with particles, its compute shader from the variant cache (render device globals + 0x1990, keyed by the emitter flags)
    std::array<std::pair<u32, u64>, 8> known{}; // (TLG_TRIMS 1024) shaders found in this loop, by the flags: only finished ones, their entry does not change any more
    u32 known_count = 0;
    for (u32 i = 0; i < R<u32>(groups + offsetof(GameArray, count)); ++i) {
        const u64 slot = R<u64>(groups) + sizeof(ParticleGroupSlot) * i;
        if (ahead && i + 2 < R<u32>(groups + offsetof(GameArray, count))) {
            const u64 next = R<u64>(slot + sizeof(ParticleGroupSlot) * 2); // the ParticleGroup two further on
            for (const u64 at : {0xa4ull, 0x280ull, 0x2c0ull, 0x300ull, 0x540ull, 0x5bcull}) {
                fetch(next + at);
            }
        }
        const s32 count = R<s32>(slot + offsetof(ParticleGroupSlot, count));
        if (static_cast<u32>(count + 1) < 2) {
            continue;
        }
        const u64 group = R<u64>(slot), emitter = R<u64>(group + offsetof(ParticleGroup, emitter));
        const u32 alive = R<u32>(R<u32>(group + offsetof(ParticleGroup, use_other_count)) != 0 ? group + offsetof(ParticleGroup, other_alive_count) : group + offsetof(ParticleGroup, alive_count));
        const float radius = R<float>(group + offsetof(ParticleGroup, radius));
        W<u32>(rd + offsetof(RenderDevice, particle_step_number), R<u32>(group + offsetof(ParticleGroup, step_number)));
        W<float>(rd + offsetof(RenderDevice, particle_alive_count), static_cast<float>(alive));
        W<float>(rd + offsetof(RenderDevice, particle_radius_squared), radius * radius);
        W<u32>(rd + offsetof(RenderDevice, particle_seed), R<u32>(group + offsetof(ParticleGroup, seed)));
        std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, particle_values[0])), reinterpret_cast<const void*>(group + offsetof(ParticleGroup, shader_values[0])), 0x10);
        W<u32>(rd + offsetof(RenderDevice, particle_words[0]), R<u32>(group + offsetof(ParticleGroup, shader_words[0])));
        W<u32>(rd + offsetof(RenderDevice, particle_words[1]), R<u32>(group + offsetof(ParticleGroup, shader_words[1])));
        W<u64>(rd + offsetof(RenderDevice, particle_zero), 0);
        std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, particle_matrix[0])), reinterpret_cast<const void*>(group + offsetof(ParticleGroup, matrix[0])), 0x40);
        W<s32>(rd + offsetof(RenderDevice, volume_count), count);
        W<u32>(rd + offsetof(RenderDevice, particle_live_count), alive);
        W<u32>(rd + offsetof(RenderDevice, particle_group_word), R<u32>(slot + offsetof(ParticleGroupSlot, shader_word)));
        W<u32>(rd + offsetof(RenderDevice, particle_zero_at_end), 0);
        UpdateBuffer(async_ctx, R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer)), rd + VolumeConstantsStart);
        std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_b[0])), 0, sizeof(SceneStack::scratch_b));
        W<u64>(sp + offsetof(SceneStack, scratch_b[0]), R<u64>(emitter + offsetof(ParticleEmitter, constant_buffer)));
        W<u64>(sp + offsetof(SceneStack, scratch_b[2]), R<u64>(emitter + offsetof(ParticleEmitter, step_constant_buffer)));
        W<u64>(sp + offsetof(SceneStack, scratch_b[4]), R<u64>(emitter + offsetof(ParticleEmitter, mesh_constant_buffer)));
        if ((R<u32>(emitter + offsetof(ParticleEmitter, shader_key)) & 8) != 0) {
            W<u64>(sp + offsetof(SceneStack, scratch_b[6]), R<u64>(emitter + offsetof(ParticleEmitter, extra_constant_buffer)));
        } else if ((R<u32>(emitter + offsetof(ParticleEmitter, shader_key)) & 0x10) != 0) {
            W<u64>(sp + offsetof(SceneStack, scratch_b[6]), R<u64>(emitter + offsetof(ParticleEmitter, other_extra_constant_buffer)));
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_constant_buffers)))(async_ctx, 1, 4, sp + offsetof(SceneStack, scratch_b[0]));
        const u32 flags = R<u32>(emitter + offsetof(ParticleEmitter, shader_key));
        W<u64>(sp + offsetof(SceneStack, scratch_c[0]), Global(At::ShaderKeyFunction));
        W<u32>(sp + offsetof(SceneStack, scratch_c[2]), flags);
        W<u32>(sp + offsetof(SceneStack, scratch_c[3]), 0);
        const u64 globals = R<u64>(Global(At::RenderDevice));
        const auto default_shader = [&] { return R<u64>(globals + offsetof(RenderDevice, compute_shaders[0].shader) + sizeof(ShaderSlot) * R<u32>(globals + offsetof(RenderDevice, default_compute_shader))); };
        u64 shader = 0;
        bool found = false;
        for (u32 k = 0; k < known_count && !found; ++k) {
            if (known[k].first == flags) {
                shader = known[k].second;
                found = true;
            }
        }
        for (u32 k = 0; !found && k < R<u32>(globals + offsetof(RenderDevice, cached_compute_shaders.count)); ++k) {
            const u64 cached = R<u64>(R<u64>(globals + offsetof(RenderDevice, cached_compute_shaders.data)) + 8ull * k);
            if (R<u32>(cached + offsetof(ShaderEntry, key)) == flags) {
                const bool finished = R<u32>(cached + offsetof(ShaderEntry, use_default)) == 0;
                shader = finished ? R<u64>(cached + offsetof(ShaderEntry, shader)) : default_shader();
                found = true;
                if (ahead && finished && known_count < known.size()) {
                    known[known_count++] = {flags, shader};
                }
                break;
            }
        }
        if (!found) {
            const u64 entry = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(ShaderEntry));
            std::memset(reinterpret_cast<void*>(entry), 0, sizeof(ShaderEntry));
            W<u64>(entry + offsetof(ShaderEntry, ready_function), Global(At::ShaderReadyCallback));
            const s32 queued = reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::FindPostShader))(R<u64>(globals + offsetof(RenderDevice, post_shader_variants[3].builder)), R<u64>(globals + offsetof(RenderDevice, post_shader_variants[3].source)),
                                                                                                         sp + offsetof(SceneStack, scratch_c[0]), entry);
            if (queued == 0) {
                for (const u64 field : {u64{offsetof(ShaderEntry, shader)}, u64{offsetof(ShaderEntry, second_owned_object)}, u64{offsetof(ShaderEntry, owned_object)}}) {
                    const u64 object = R<u64>(entry + field);
                    if (object == 0) {
                        continue;
                    }
                    if (std::atomic_ref<u64>(*reinterpret_cast<u64*>(object + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
                    }
                    if (field != offsetof(ShaderEntry, owned_object)) {
                        W<u64>(entry + field, 0);
                    }
                }
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::Delete))(entry);
                shader = default_shader();
            } else {
                W<u32>(entry + offsetof(ShaderEntry, use_default), 0);
                std::memcpy(reinterpret_cast<void*>(entry + offsetof(ShaderEntry, ready_function)), reinterpret_cast<const void*>(sp + offsetof(SceneStack, scratch_c[0])), 0x10);
                EngineArrayPush(globals + offsetof(RenderDevice, cached_compute_shaders), entry);
                shader = R<u64>(entry + offsetof(ShaderEntry, shader));
            }
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, set_compute_shader)))(async_ctx, shader, 0, 0);
        if (!no_sim) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, dispatch)))(async_ctx, static_cast<u32>(count + 0x3f) >> 6, 1, 1);
        }
        std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_b[0])), 0, sizeof(SceneStack::scratch_b));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_constant_buffers)))(async_ctx, 1, 4, sp + offsetof(SceneStack, scratch_b[0]));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, set_compute_shader)))(async_ctx, 0, 0, 0);
        s10_group_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    {
        u32 expected = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(groups + offsetof(GameArray, lock))).compare_exchange_strong(expected, 0); // the list's lock
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(async_ctx, offsetof(ContextFunctions, wait_for_dispatches)))(async_ctx);
    std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), 0, 0x40);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_write_views)))(async_ctx, 0, 6, sp + offsetof(SceneStack, scratch_d[0]), 0);
    std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[0])), 0, 0x40);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_shader_views)))(async_ctx, 0, 6, sp + offsetof(SceneStack, scratch_a[0]));
    c->r13 = async_ctx;
    s10a_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::ParticleSetupEnd);
}

u64 PS4_SYSV_ABI ShadowMasks(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, async_ctx = c->r13;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(async_ctx, offsetof(ContextFunctions, wait_for_dispatches)))(async_ctx);
    W<u64>(sp + offsetof(SceneStack, async_context), async_ctx);
    const u64 rd = R<u64>(sp + offsetof(SceneStack, render_device)), view = R<u64>(sp + offsetof(SceneStack, view));
    reinterpret_cast<Call2>(Global(At::EnvFinish))(R<u64>(rd + offsetof(RenderDevice, scene_depth)), R<u64>(rd + offsetof(RenderDevice, context)));
    const u64 previous = R<u64>(rd + offsetof(RenderDevice, scene_depth));
    const u64 depth = R<u64>(previous + offsetof(DepthTarget, depth_view)), depth_view = R<u64>(R<u64>(previous + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
    const u64 env_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
    if (R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
        const float bias = R<u32>(Global(At::ParityBit)) != 0 ? R<float>(Global(At::Number0_5_10)) : R<float>(Global(At::NumberMinus0_5_20));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::ProLodBias))(R<u64>(rd + offsetof(RenderDevice, context)), bias);
    }
    std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), 0, 0x10); // the clear color: zero, as the engine writes it right before
    Clear(rd, R<u64>(R<u64>(env_texture + offsetof(TileTargets, target_sets[4])) + offsetof(TargetSet, target_views)), sp + offsetof(SceneStack, scratch_d[0]));
    const u64 mask = R<u64>(env_texture + offsetof(TileTargets, target_sets[4]));
    if (R<u8>(view + offsetof(RenderView, cascade_count)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(At::SunShadowMask))(rd, mask, depth, depth_view, view); // 5 arguments: r8 = the view (the engine loads it right before)
    }
    for (u32 i = 0; i < R<u32>(rd + offsetof(RenderDevice, shadowed_light_count)); ++i) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32, u32)>(Global(At::SunShadowMaskFiltered))(rd, view, mask, depth, depth_view, R<u32>(rd + offsetof(RenderDevice, shadowed_light_ids) + 4ull * i), 0);
        s11_spot_boxes.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_count)), 0, sizeof(u32) + sizeof(GraphicsContext::target_views));
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), 0);
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
    }
    c->rcx = view;
    c->r13 = rd;
    c->r14 = depth; // the engine's registers at ShadowMasksEnd (read there when the engine runs the stages after this one)
    c->r15 = mask;
    c->rbx = R<u32>(rd + offsetof(RenderDevice, shadowed_light_count));
    s11_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::ShadowMasksEnd);
}

namespace {
u64 GpuView(u64 rd, u64 texture) {
    const u64 gpu = reinterpret_cast<Call2>(Global(At::RenderDataOf))(rd, texture);
    return gpu != 0 ? R<u64>(gpu + offsetof(GpuTexture, shader_view)) : 0;
}
float ClampCloudScale(float x) {
    const float low = R<float>(Global(At::Number0_1_5)), one = R<float>(Global(At::ShadowClearDepth));
    if (low > x) {
        return low;
    }
    return one > x ? x : one;
}
void Atmosphere(u64 rd, u64 view, u64 sp) {
    const u64 scene = R<u64>(view + offsetof(RenderView, environment));
    const u64 S = R<u64>(scene + offsetof(ViewEnvironment, sky_settings)), E = R<u64>(scene + offsetof(ViewEnvironment, settings));
    const u64 env_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
    const u64 env = R<u64>(env_texture), env2 = R<u64>(env_texture + offsetof(TileTargets, target_sets[1]));
    W<u32>(sp + offsetof(SceneStack, scratch_d[0]), 0x3f800000);
    const float scale = ClampCloudScale(R<float>(S + offsetof(SkySettings, cloud_target_scale)));
    const s64 w = static_cast<s64>(scale * static_cast<float>(R<u32>(env2 + offsetof(TargetSet, width))));
    const s64 h = static_cast<s64>(scale * static_cast<float>(R<u32>(env2 + offsetof(TargetSet, height))));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, s64, s64, u32)>(Global(At::DrawSkyClouds))(rd, w, h, R<u32>(R<u64>(env + offsetof(TargetSet, textures)) + offsetof(RenderTexture, samples)));
    s12_atmosphere.fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(rd + offsetof(RenderDevice, cloud_resource)) == 0 || R<u64>(rd + offsetof(RenderDevice, cloud_target)) == 0) {
        return;
    }
    {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(ctx + offsetof(GraphicsContext, target_count), 1);
        W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(R<u64>(rd + offsetof(RenderDevice, cloud_target)) + offsetof(RenderTexture, target_view)));
        std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), 0);
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        const u64 target = R<u64>(rd + offsetof(RenderDevice, cloud_target));
        W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].x), 0);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].y), 0);
        W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), static_cast<float>(R<u32>(target + offsetof(RenderTexture, width))));
        W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), static_cast<float>(R<u32>(target + offsetof(RenderTexture, height))));
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
        W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
    }
    BuildAtmosphereBlock(view, reinterpret_cast<u8*>(rd + offsetof(RenderDevice, atmosphere_constants)));
    {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        UpdateBuffer(ctx, R<u64>(rd + offsetof(RenderDevice, atmosphere_constant_buffer)), rd + offsetof(RenderDevice, atmosphere_constants));
        W<u64>(ctx + offsetof(GraphicsContext, vertex_constant_buffers[0xc]), R<u64>(rd + offsetof(RenderDevice, atmosphere_constant_buffer)));
        W<u64>(ctx + offsetof(GraphicsContext, pixel_constant_buffers[0xc]), R<u64>(rd + offsetof(RenderDevice, atmosphere_constant_buffer)));
    }
    SetDefaultRasterizer(rd);
    SetBlend(rd, offsetof(RenderDevice, blend_states));
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
    u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[5])));
    if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != 4) {
        W<u32>(ctx + offsetof(GraphicsContext, topology), 4);
        W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
    }
    SetShader(ctx, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[66].shader)), 1);
    SetShader(ctx, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[72].shader)), 2);
    u64 views[11];
    for (u32 k = 0; k < 6; ++k) {
        views[k] = GpuView(rd, R<u64>(S + offsetof(SkySettings, textures) + 8ull * k));
    }
    views[6] = GpuView(rd, R<u64>(E + offsetof(EnvironmentSettings, other_textures)));
    views[7] = GpuView(rd, R<u64>(E + offsetof(EnvironmentSettings, other_textures[1])));
    views[8] = GpuView(rd, R<u64>(S + offsetof(SkySettings, textures[6])));
    views[9] = GpuView(rd, R<u64>(S + offsetof(SkySettings, textures[7])));
    ctx = R<u64>(rd + offsetof(RenderDevice, context));
    for (u32 k = 0; k < 10; ++k) {
        W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[1]) + 8ull * k, views[k]);
    }
    // the cloud dome
    u64 dome_texture = 0;
    if (const u64 dome = R<u64>(rd + offsetof(RenderDevice, cloud_dome)); dome != 0) {
        dome_texture = R<u64>(dome + offsetof(MeshBuffer, holder));
        if (dome_texture == 0) {
            dome_texture = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(MeshBufferHolder));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::LightBufferConstruct))(dome_texture);
            W<u64>(dome_texture, Global(At::BufferHolderFunctions));
            W<u64>(dome_texture + offsetof(MeshBufferHolder, buffers), 0);
            reinterpret_cast<Call2>(Global(At::SetBufferHolder))(dome_texture, dome);
            W<u64>(dome + offsetof(MeshBuffer, holder), dome_texture);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::MakeBufferHolder))(dome_texture, R<u64>(rd + offsetof(RenderDevice, context)), dome, 0);
        }
    }
    if (dome_texture != 0) {
        const u64 work = R<u64>(dome_texture + offsetof(MeshBufferHolder, buffers));
        const u64 vertex_view = R<u64>(R<u64>(work + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
        const u64 index_object = R<u64>(work + offsetof(GpuBuffers, index_object));
        const u64 index_view = index_object != 0 ? R<u64>(index_object + offsetof(GpuBufferObject, buffer)) : 0;
        ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u64>(ctx + offsetof(GraphicsContext, vertex_buffers), R<u64>(vertex_view + offsetof(GpuBuffer, buffer)));
        W<u32>(ctx + offsetof(GraphicsContext, vertex_strides), R<u32>(vertex_view + offsetof(GpuBuffer, stride)));
        W<u32>(ctx + offsetof(GraphicsContext, vertex_offsets), 0);
        W<u64>(ctx + offsetof(GraphicsContext, index_buffer), index_view != 0 ? R<u64>(index_view + offsetof(GpuBuffer, buffer)) : 0);
        W<u64>(ctx + offsetof(GraphicsContext, index_format), 0x39);
        const u64 none = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
        const u64 e = R<u64>(ItemAt<u64>(R<u64>(work + offsetof(GpuBuffers, streams)), StreamNumber::CloudDomePoints));
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_shader_views), R<u64>(R<u64>((e != none ? e : 0) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view)));
        SetBlend(rd, offsetof(RenderDevice, blend_states[1]));
        const u64 mesh = R<u64>(R<u64>(rd + offsetof(RenderDevice, cloud_dome)) + offsetof(MeshBuffer, index_buffer));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32)>(Global(At::DrawIndexed))(R<u64>(rd + offsetof(RenderDevice, context)), static_cast<u32>(static_cast<u64>(R<u32>(mesh + offsetof(IndexInfo, bytes))) / R<u32>(mesh + offsetof(IndexInfo, stride))), 0, 0, 1);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_shader_views), 0);
    }
    // the composite
    ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].x), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].y), 0);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), static_cast<float>(R<u32>(env2 + offsetof(TargetSet, width))));
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), static_cast<float>(R<u32>(env2 + offsetof(TargetSet, height))));
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
    W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), 0);
    ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u32>(ctx + offsetof(GraphicsContext, target_count), 3);
    W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(env2 + offsetof(TargetSet, target_views)));
    W<u64>(ctx + offsetof(GraphicsContext, target_views[1]), R<u64>(env + offsetof(TargetSet, target_views)));
    W<u64>(ctx + offsetof(GraphicsContext, target_views[2]), R<u64>(R<u64>(rd + offsetof(RenderDevice, velocity_targets) + 8ull * R<u32>(rd + offsetof(RenderDevice, velocity_index))) + offsetof(RenderTexture, target_view)));
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[3])), 0, sizeof(u64) * 5);
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)));
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
    SetBlend(rd, offsetof(RenderDevice, blend_states));
    ctx = R<u64>(rd + offsetof(RenderDevice, context));
    SetShader(ctx, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[65].shader)), 1);
    SetShader(ctx, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[71].shader)), 2);
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views), R<u64>(R<u64>(rd + offsetof(RenderDevice, cloud_target)) + offsetof(RenderTexture, shader_view)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOn))(rd);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), 3, 0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(GraphicsContext::pixel_shader_views));
    s12_clouds.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI SkyEnd(GuestHooks::MidContext* c) {
    if (!t_s12_armed) {
        return 0;
    }
    t_s12_armed = false;
    const u8* engine = reinterpret_cast<const u8*>(c->rbx + offsetof(RenderDevice, atmosphere_constants));
    s12v_frames.fetch_add(1, std::memory_order_relaxed);
    for (u32 w = 0; w < sizeof(AtmosphereConstants); w += 4) {
        if (std::memcmp(engine + w, t_s12_ours + w, 4) == 0) {
            s12v_exact.fetch_add(1, std::memory_order_relaxed);
        } else {
            s12v_differ.fetch_add(1, std::memory_order_relaxed);
            u32 expected = 0xffffffffu;
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1) < 12) {
                u32 a, b;
                std::memcpy(&a, engine + w, 4);
                std::memcpy(&b, t_s12_ours + w, 4);
                LOG_WARNING(Render, "S12 verify: frame {} + {:#x}: engine {:#x}, ours {:#x}", s12v_frames.load(), w, a, b);
            }
            if (s12v_first_offset.compare_exchange_strong(expected, w)) {
                u32 a, b;
                std::memcpy(&a, engine + w, 4);
                std::memcpy(&b, t_s12_ours + w, 4);
                LOG_WARNING(Render, "S12 verify: atmosphere block + {:#x}: engine {:#x}, ours {:#x}", w, a, b);
            }
        }
    }
    return 0;
}

u64 PS4_SYSV_ABI Sky(GuestHooks::MidContext* c) {
    const u64 view = c->rcx, rd = c->r13, sp = c->rsp;
    if (R<u64>(view + offsetof(RenderView, sky_texture)) == 0) {
        std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, light_clear_value[0])), reinterpret_cast<const void*>(Global(At::SkyConstantsDefault)), 0x10);
        reinterpret_cast<ClearRtvFn>(Global(At::ClearRtv))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(R<u64>(sp + offsetof(SceneStack, light_targets)) + offsetof(TargetSet, target_views)), sp + offsetof(SceneStack, light_clear_value[0]));
        s12_no_sky.fetch_add(1, std::memory_order_relaxed);
    } else {
        if (R<u32>(R<u64>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, sky_settings)) + offsetof(SkySettings, sky_flags)) != 0) {
            if (S12VerifyOn()) {
                BuildAtmosphereBlock(view, t_s12_ours);
                t_s12_armed = R<u64>(rd + offsetof(RenderDevice, cloud_resource)) != 0 && R<u64>(rd + offsetof(RenderDevice, cloud_target)) != 0; // the engine writes the block only with the cloud targets
                s12_atmosphere_engine.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            Atmosphere(rd, view, sp);
            c->r9 = view;
            c->rbx = rd;
            s12_frames.fetch_add(1, std::memory_order_relaxed);
            return Global(At::SkyEnd);
        }
        const u64 env_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
        const u64 env = R<u64>(env_texture), env2 = R<u64>(env_texture + offsetof(TileTargets, target_sets[1]));
        {
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u32>(ctx + offsetof(GraphicsContext, target_count), 3);
            W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(env2 + offsetof(TargetSet, target_views)));
            W<u64>(ctx + offsetof(GraphicsContext, target_views[1]), R<u64>(env + offsetof(TargetSet, target_views)));
            W<u64>(ctx + offsetof(GraphicsContext, target_views[2]), R<u64>(R<u64>(rd + offsetof(RenderDevice, velocity_targets) + 8ull * R<u32>(rd + offsetof(RenderDevice, velocity_index))) + offsetof(RenderTexture, target_view)));
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[3])), 0, sizeof(u64) * 5);
            W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)));
            W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        }
        if (const u64 sky = R<u64>(view + offsetof(RenderView, sky_texture)); sky != 0) {
            const bool small = R<u32>(sky + offsetof(GameTexture, dimension)) == 3;
            const u32 indices = small ? 0x24 : 0x8e8;
            const u64 vertices = R<u64>(rd + (small ? offsetof(RenderDevice, sky_box_vertices) : offsetof(RenderDevice, sky_dome_vertices))), index_buffer = R<u64>(rd + (small ? offsetof(RenderDevice, sky_box_indices) : offsetof(RenderDevice, sky_dome_indices)));
            const u64 vs = R<u64>(rd + (small ? offsetof(RenderDevice, vertex_shaders[64].shader) : offsetof(RenderDevice, vertex_shaders[67].shader))), ps = R<u64>(rd + (small ? offsetof(RenderDevice, pixel_shaders[70].shader) : offsetof(RenderDevice, pixel_shaders[73].shader)));
            SetDefaultRasterizer(rd);
            SetBlend(rd, offsetof(RenderDevice, blend_states));
            SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
            u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u64>(ctx + offsetof(GraphicsContext, vertex_buffers), vertices);
            W<u32>(ctx + offsetof(GraphicsContext, vertex_strides), 0x10);
            W<u32>(ctx + offsetof(GraphicsContext, vertex_offsets), 0);
            W<u64>(ctx + offsetof(GraphicsContext, index_buffer), index_buffer);
            W<u64>(ctx + offsetof(GraphicsContext, index_format), 0x39);
            W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
            if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != 4) {
                W<u32>(ctx + offsetof(GraphicsContext, topology), 4);
                W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
            }
            SetShader(ctx, offsetof(GraphicsContext, vertex_shader), vs, 1);
            SetShader(ctx, offsetof(GraphicsContext, pixel_shader), ps, 2);
            const u64 gpu = reinterpret_cast<Call2>(Global(At::RenderDataOf))(rd, sky);
            W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views), gpu != 0 ? R<u64>(gpu + offsetof(GpuTexture, shader_view)) : 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOn))(rd);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32)>(Global(At::DrawIndexed))(R<u64>(rd + offsetof(RenderDevice, context)), indices, 0, 0, 1);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
            s12_mesh.fetch_add(1, std::memory_order_relaxed);
        }
    }
    c->r9 = view;
    c->rbx = rd;
    s12_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::SkyEnd);
}

namespace {
/// DrawZPass with a pass record at rsp + 0x860: bytes + 0x0d and + 0x14 as given, mode 3.
void ZPassRecord(u64 rd, u64 sp, u64 list, u8 b0d, u8 b14) {
    const u64 pass = sp + offsetof(SceneStack, scratch_d[0]);
    W<u64>(pass + offsetof(DrawListPass, list), list);
    W<u32>(pass + offsetof(DrawListPass, kind), 0);
    W<u8>(pass + offsetof(DrawListPass, is_cached), 0);
    W<u8>(pass + offsetof(DrawListPass, shadow_only), b0d);
    W<u32>(pass + offsetof(DrawListPass, first_draw), 0);
    W<u8>(pass + offsetof(DrawListPass, skip_state), b14);
    W<u32>(pass + offsetof(DrawListPass, shadow_mask), 0);
    W<u8>(pass + offsetof(DrawListPass, keep_order), 0);
    W<u8>(pass + offsetof(DrawListPass, is_reversed), 0);
    W<u32>(pass + offsetof(DrawListPass, mode), 3);
    W<u64>(pass + offsetof(DrawListPass, view), 0);
    reinterpret_cast<Call2>(Global(At::DrawZPass))(rd, pass);
}
void UnbindTargets(u64 rd, u64 depth) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_count)), 0, sizeof(u32) + sizeof(GraphicsContext::target_views));
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
}
void DepthOnlyTarget(u64 rd, u64 depth) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u32>(ctx + offsetof(GraphicsContext, target_count), 5);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), 0, 0x40);
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
}
void Viewport(u64 rd, u32 w, u32 h) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].x), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].y), 0);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), static_cast<float>(w));
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), static_cast<float>(h));
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
    W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
}
void Topology(u64 rd, u32 topology) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != topology) {
        W<u32>(ctx + offsetof(GraphicsContext, topology), topology);
        W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
    }
}
/// The engine's graphics -> async label (S9's idiom): label 0x11 from the label pool, the backend fence for 0x10 at the graphics end of pipe, handed to the async context.
void AsyncLabelFor(u64 async_ctx) {
    const u64 wait = Vcall(async_ctx, offsetof(ContextFunctions, wait_for_label));
    const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, frame_memory)), 8, 0x40);
    W<u64>(label, 0x11);
    NativeDraw::GraphicsLabelFence(label & 0xfffffffff8ull);
    reinterpret_cast<Call2>(wait)(async_ctx, label);
}
} // namespace

u64 PS4_SYSV_ABI LightCull(GuestHooks::MidContext* c) {
    SkyEnd(c); // S12's verify end sits at this address
    const u64 view = c->r9, rd = c->rbx, sp = c->rsp;
    const auto previous_depth = [&] { return R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)); };
    if (R<u8>(sp + offsetof(SceneStack, has_late_draws)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOn))(rd);
        UnbindTargets(rd, previous_depth());
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[3]), 8);
        if (R<u32>(view + offsetof(RenderView, late_draws.count)) != 0) {
            if (const u64 d = previous_depth(); d != 0) {
                DepthOnlyTarget(rd, d);
            }
            SetDefaultRasterizer(rd);
            SetBlend(rd, offsetof(RenderDevice, blend_states));
            ZPassRecord(rd, sp, view + offsetof(RenderView, late_draws), 0, 1);
        }
        if (R<u32>(view + offsetof(RenderView, draw_lists[DrawList::late_transparent].count)) != 0) {
            if (const u64 d = previous_depth(); d != 0) {
                DepthOnlyTarget(rd, d);
            }
            SetDefaultRasterizer(rd);
            SetBlend(rd, offsetof(RenderDevice, blend_states));
            ZPassRecord(rd, sp, view + offsetof(RenderView, draw_lists[DrawList::late_transparent]), 0, 1);
        }
        const u64 object = R<u64>(view + offsetof(RenderView, output));
        Viewport(rd, R<u32>(object + offsetof(ViewOutput, width)), R<u32>(object + offsetof(ViewOutput, height)));
        SetDefaultRasterizer(rd);
        SetBlend(rd, offsetof(RenderDevice, blend_states[22]));
        SetDepthStencil(rd, (R<u8>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, flags)) & 4) == 0 ? offsetof(RenderDevice, depth_stencil_states[7]) : offsetof(RenderDevice, depth_stencil_states[11]), 8);
        {
            const u64 env = R<u64>(sp + offsetof(SceneStack, main_targets));
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u32>(ctx + offsetof(GraphicsContext, target_count), 2);
            W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(env + offsetof(TargetSet, target_views[2])));
            W<u64>(ctx + offsetof(GraphicsContext, target_views[1]), R<u64>(env + offsetof(TargetSet, target_views[3])));
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[2])), 0, sizeof(u64) * 6);
            W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(ctx + offsetof(GraphicsContext, depth_view), previous_depth());
            W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
            W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), 0);
        }
        Topology(rd, 5);
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[42].shader)), 1);
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[24].shader)), 2);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), 3, 0);
        UnbindTargets(rd, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
        UnbindTargets(rd, 0);
        reinterpret_cast<Call2>(Global(At::EnvFinish))(R<u64>(rd + offsetof(RenderDevice, scene_depth)), R<u64>(rd + offsetof(RenderDevice, context)));
        s13_depth_flag.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, custom_items.count)); ++i) {
        const u64 item = R<u64>(R<u64>(view + offsetof(RenderView, custom_items.data)) + 8ull * i);
        if ((R<u8>(item + offsetof(CustomItem, stage_bits)) & 1) != 0) {
            reinterpret_cast<Call2>(Vcall(item, offsetof(CustomItemFunctions, prepare)))(item, view);
            s13_callbacks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const u64 env_texture = R<u64>(sp + offsetof(SceneStack, tile_targets));
    const u64 current_depth = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)), prior_depth = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
    UnbindTargets(rd, 0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(Global(At::TileLightCull))(R<u64>(env_texture + offsetof(TileTargets, tile_buffers)), R<u64>(rd + offsetof(RenderDevice, context)), current_depth, prior_depth,
                                                                                         R<u64>(R<u64>(R<u64>(sp + offsetof(SceneStack, main_targets)) + offsetof(TargetSet, textures[3])) + offsetof(RenderTexture, shader_view)), R<u64>(sp + offsetof(SceneStack, caster_lists)), view);
    {
        const u64 object = R<u64>(sp + offsetof(SceneStack, output));
        Viewport(rd, R<u32>(object + offsetof(ViewOutput, width)), R<u32>(object + offsetof(ViewOutput, height)));
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForCompute))(R<u64>(rd + offsetof(RenderDevice, context)));
    AsyncLabelFor(R<u64>(sp + offsetof(SceneStack, async_context)));
    c->r12 = view;
    c->r13 = rd;
    s13_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::TileLightsEnd);
}

namespace {
/// The lighting target set L as the engine's OMSetRenderTargets (count at L + 0x80, at most 8) with `depth`; false when the count is over 8 (the engine's assert).
bool SetTargetList(u64 rd, u64 set, u64 depth) {
    const u32 count = R<u32>(set + offsetof(TargetSet, count));
    if (count >= 9) {
        return false;
    }
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u32>(ctx + offsetof(GraphicsContext, target_count), count);
    std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), reinterpret_cast<const void*>(set + offsetof(TargetSet, target_views)), 8ull * count);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views) + 8ull * count), 0, 8ull * (8 - count));
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
    return true;
}
} // namespace

u64 PS4_SYSV_ABI DeferredLighting(GuestHooks::MidContext* c) {
    const u64 view = c->r12, rd = c->r13, sp = c->rsp;
    const u64 lights = R<u64>(sp + offsetof(SceneStack, light_targets));
    if (R<u32>(lights + offsetof(TargetSet, count)) >= 9) {
        return 0; // the engine's assert path
    }
    const u64 depth = R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, depth_view));
    W<u64>(sp + offsetof(SceneStack, pass_value_f), lights + offsetof(TargetSet, target_views));
    SetTargetList(rd, lights, depth);
    const u64 scene = R<u64>(view + offsetof(RenderView, environment));
    const u64 t0 = R<u64>(scene + offsetof(ViewEnvironment, textures)), t1 = R<u64>(scene + offsetof(ViewEnvironment, textures[1]));
    W<u64>(sp + offsetof(SceneStack, pass_value_d), t0);
    const u64 env_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
    const u64 env = R<u64>(env_texture);
    W<u64>(sp + offsetof(SceneStack, pass_value_g), t1);
    SetDefaultRasterizer(rd);
    SetBlend(rd, offsetof(RenderDevice, blend_states));
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[1]), 0);
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), 0);
    Topology(rd, 5);
    const u32 second_list = R<u32>(view + offsetof(RenderView, near_batches.count));
    if ((R<u32>(view + offsetof(RenderView, draw_lists[DrawList::main].count)) | second_list) != 0) {
        s14_lit.fetch_add(1, std::memory_order_relaxed);
        const u32 flags = R<u32>(scene + offsetof(ViewEnvironment, flags));
        const u32 b0 = flags & 1, b1 = flags & 2;
        const u64 current_depth = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
        const bool compute = R<u32>(R<u64>(scene + offsetof(ViewEnvironment, scene_target)) + offsetof(SceneTarget, lighting_kind)) == 1;
        const auto gbuffer = [&](u32 k) { return R<u64>(R<u64>(env + offsetof(TargetSet, textures) + 8ull * k) + offsetof(RenderTexture, shader_view)); };
        const u64 holder7 = R<u64>(env_texture + offsetof(TileTargets, tile_buffers));
        if (b1 == 0) {
            if (second_list != 0) {
                SetBlend(rd, offsetof(RenderDevice, blend_states[5]));
            }
            const u64 v_t0 = t0 != 0 ? GpuView(rd, t0) : 0, v_t1 = t1 != 0 ? GpuView(rd, t1) : 0;
            const u64 inputs[16] = {current_depth, gbuffer(0), gbuffer(1), gbuffer(2), gbuffer(3), 0, v_t0, v_t1,
                                    R<u64>(R<u64>(R<u64>(env_texture + offsetof(TileTargets, target_sets[4])) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)), R<u64>(rd + offsetof(RenderDevice, light_buffer_view)), R<u64>(rd + offsetof(RenderDevice, other_light_buffer_view)), R<u64>(holder7 + offsetof(TileBuffers, light_index_view)),
                                    R<u64>(holder7 + offsetof(TileBuffers, grid_view)), 0, 0, R<u64>(rd + offsetof(RenderDevice, shared_input_view))};
            if (compute) {
                const u32 shader = b0 * 2 + (second_list != 0 ? 4 : 0);
                const u64 buffers[10] = {R<u64>(rd + offsetof(RenderDevice, frame_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, object_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)), 0, R<u64>(rd + offsetof(RenderDevice, light_mask_buffer)), R<u64>(rd + offsetof(RenderDevice, cascade_constant_buffer)),
                                         R<u64>(rd + offsetof(RenderDevice, scene_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, sky_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, screen_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, decal_constant_buffer))};
                std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[0])), buffers, sizeof(buffers));
                const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(ctx, offsetof(ContextFunctions, set_constant_buffers)))(ctx, 0, 10, sp + offsetof(SceneStack, scratch_a[0]));
                UnbindTargets(rd, 0);
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_write_views), R<u64>(R<u64>(lights + offsetof(TargetSet, textures)) + offsetof(RenderTexture, write_view)));
                std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_shader_views)), inputs, sizeof(inputs));
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_shader), R<u64>(rd + offsetof(RenderDevice, compute_shaders) + sizeof(ShaderSlot) * shader));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(At::SetComputeState))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(holder7 + offsetof(TileBuffers, counter_buffer)), 0xc);
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_shader), R<u64>(rd + offsetof(RenderDevice, compute_shaders) + sizeof(ShaderSlot) * (shader + 1)));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(At::SetComputeState))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(holder7 + offsetof(TileBuffers, counter_buffer)), 0);
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForCompute))(R<u64>(rd + offsetof(RenderDevice, context)));
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_write_views), 0);
                SetTargetList(rd, lights, R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, depth_view)));
                s14_first_compute.fetch_add(1, std::memory_order_relaxed);
            } else {
                SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[42].shader)), 1);
                SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders) + sizeof(ShaderSlot) * (b0 + 0x15)), 2);
                std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), inputs, sizeof(inputs));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), 3, 0);
                s14_first_pixel.fetch_add(1, std::memory_order_relaxed);
            }
            std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, 0x80);
            std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_shader_views)), 0, 0x80);
            SetBlend(rd, offsetof(RenderDevice, blend_states[5]));
        }
        // the second set
        const u64 v_t1 = t1 != 0 ? GpuView(rd, t1) : 0;
        // slots 0..20 (ctx + 0x1980 / + 0x980 .. + 0xa27): 7..16 are zero
        const u64 inputs[21] = {current_depth, gbuffer(0), gbuffer(1), gbuffer(2), gbuffer(3), 0, v_t1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                R<u64>(rd + offsetof(RenderDevice, caster_lists[0].view)), R<u64>(rd + offsetof(RenderDevice, item_buffer_views)), R<u64>(holder7 + offsetof(TileBuffers, list_views)), R<u64>(rd + offsetof(RenderDevice, shared_input_view))}; // slot 19: env set + 0x38 -> + 0x38 (one load)
        u32 cs = 8, ps = 0x19;
        u64 special_views[10] = {};
        bool special = false;
        if ((b1 | b0) != 0) {
            const u64 object = R<u64>(view + offsetof(RenderView, extra_lighting));
            if (object != 0 && R<u32>(object + offsetof(ExtraLighting, second_textures.count)) == 3 && R<u32>(object + offsetof(ExtraLighting, first_textures.count)) == 7) {
                for (u32 k = 0; k < 7; ++k) {
                    special_views[k] = GpuView(rd, R<u64>(R<u64>(R<u64>(view + offsetof(RenderView, extra_lighting)) + offsetof(ExtraLighting, first_textures.data)) + 8ull * k));
                }
                for (u32 k = 0; k < 3; ++k) {
                    special_views[7 + k] = GpuView(rd, R<u64>(R<u64>(R<u64>(view + offsetof(RenderView, extra_lighting)) + offsetof(ExtraLighting, second_textures.data)) + 8ull * k));
                }
                special = true;
                const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
                if (compute) {
                    std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, compute_shader_views[40])), special_views, sizeof(special_views));
                    cs = 9;
                } else {
                    std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, pixel_shader_views[40])), special_views, sizeof(special_views));
                    const u32 kind = R<u32>(scene + offsetof(ViewEnvironment, lighting_kind));
                    ps = kind == 2 ? 0x1c : (kind == 1 ? 0x1b : 0x1a);
                }
                s14_special.fetch_add(1, std::memory_order_relaxed);
            }
        }
        (void)special;
        if (compute) {
            UnbindTargets(rd, 0);
            W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_write_views), R<u64>(R<u64>(lights + offsetof(TargetSet, textures)) + offsetof(RenderTexture, write_view)));
            std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_shader_views)), inputs, sizeof(inputs));
            W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_shader), R<u64>(rd + offsetof(RenderDevice, compute_shaders) + sizeof(ShaderSlot) * cs));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(At::DispatchWithFence))(R<u64>(rd + offsetof(RenderDevice, context)), (R<u32>(lights + offsetof(TargetSet, width)) + 7) >> 3,
                                                                                          (R<u32>(lights + offsetof(TargetSet, height)) + 7) >> 3, 1);
            W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_write_views), 0);
            SetTargetList(rd, lights, R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, depth_view)));
            s14_second_compute.fetch_add(1, std::memory_order_relaxed);
        } else {
            SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[43].shader)), 1);
            SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders) + sizeof(ShaderSlot) * ps), 2);
            std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), inputs, sizeof(inputs));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), 3, 0);
            s14_second_pixel.fetch_add(1, std::memory_order_relaxed);
        }
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(u64) * 21);
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, compute_shader_views)), 0, sizeof(u64) * 21);
    }
    c->r14 = view;
    c->r13 = rd;
    c->r12 = env_texture;
    c->rdx = env;
    s14_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::DeferredLightingEnd);
}

u64 PS4_SYSV_ABI AmbientOcclusion(GuestHooks::MidContext* c) {
    const u64 view = c->r14, rd = c->r13, sp = c->rsp, env_texture = c->r12, env = c->rdx;
    const u64 scene = R<u64>(view + offsetof(RenderView, environment));
    if (R<u32>(view + offsetof(RenderView, extra_vertex_batches.count)) != 0 && (R<u8>(scene + offsetof(ViewEnvironment, flags)) & 2) == 0) {
        SetDefaultRasterizer(rd);
        SetBlend(rd, offsetof(RenderDevice, blend_states[5]));
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[9]), 0x10);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), 0);
        Topology(rd, 5);
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[42].shader)), 1);
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[23].shader)), 2);
        const u64 t0 = R<u64>(sp + offsetof(SceneStack, pass_value_d)), t1 = R<u64>(sp + offsetof(SceneStack, pass_value_g));
        const u64 v_t0 = t0 != 0 ? GpuView(rd, t0) : 0, v_t1 = t1 != 0 ? GpuView(rd, t1) : 0;
        const auto gbuffer = [&](u32 k) { return R<u64>(R<u64>(env + offsetof(TargetSet, textures) + 8ull * k) + offsetof(RenderTexture, shader_view)); };
        const u64 inputs[16] = {R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)), gbuffer(0), gbuffer(1), gbuffer(2), gbuffer(3), 0, v_t0, v_t1,
                                R<u64>(R<u64>(R<u64>(env_texture + offsetof(TileTargets, target_sets[4])) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)), R<u64>(rd + offsetof(RenderDevice, light_buffer_view)), R<u64>(rd + offsetof(RenderDevice, other_light_buffer_view)), R<u64>(R<u64>(env_texture + offsetof(TileTargets, tile_buffers)) + offsetof(TileBuffers, light_index_view)),
                                0, 0, 0, R<u64>(rd + offsetof(RenderDevice, shared_input_view))};
        std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), inputs, sizeof(inputs));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), 3, 0);
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, 0x80);
        s15_second_pass.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 async_ctx = R<u64>(sp + offsetof(SceneStack, async_context));
    const auto global_cbs = [&] {
        const u64 buffers[10] = {R<u64>(rd + offsetof(RenderDevice, frame_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, object_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)), 0, R<u64>(rd + offsetof(RenderDevice, light_mask_buffer)), R<u64>(rd + offsetof(RenderDevice, cascade_constant_buffer)),
                                 R<u64>(rd + offsetof(RenderDevice, scene_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, sky_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, screen_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, decal_constant_buffer))};
        std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[0])), buffers, sizeof(buffers));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_constant_buffers)))(async_ctx, 0, 10, sp + offsetof(SceneStack, scratch_a[0]));
    };
    global_cbs();
    const u64 features = R<u64>(sp + offsetof(SceneStack, feature_bits));
    if (static_cast<s8>(static_cast<u8>(features)) < 0) {
        reinterpret_cast<Call2>(Global(At::StartAmbientOcclusion))(async_ctx, view);
        s15_ssao.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(sp + offsetof(SceneStack, pass_value_e), static_cast<u32>(features) & 0x40);
    if ((features & 0x40) != 0) {
        const u64 globals = R<u64>(Global(At::RenderDevice));
        const u64 env2_texture = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
        const u64 h = R<u64>(env2_texture + offsetof(TileTargets, occlusion_history));
        W<u32>(h + offsetof(OcclusionHistory, history_index), R<s32>(view + offsetof(RenderView, paused_index)) == -1 ? (R<u32>(h + offsetof(OcclusionHistory, history_index)) ^ 1) : 0);
        const auto history = [&](u32 index) { return R<u64>(h + offsetof(OcclusionHistory, history) + 8ull * index); };
        const auto set_uav = [&](u64 value) {
            W<u64>(sp + offsetof(SceneStack, scratch_c[0]), value);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_write_views)))(async_ctx, 0, 1, sp + offsetof(SceneStack, scratch_c[0]), 0);
        };
        const auto dispatch = [&](u64 shader) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, set_compute_shader)))(async_ctx, shader, 0, 0);
            const u64 size = R<u64>(h);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(async_ctx, offsetof(ContextFunctions, dispatch)))(async_ctx, (static_cast<u32>(size) + 7) >> 3,
                                                                                               (static_cast<u32>(size >> 32) + 7) >> 3, 1);
        };
        const u64 shadowed = R<u64>(rd + offsetof(RenderDevice, masked_light_count));
        if (shadowed == 0) {
            set_uav(R<u64>(history(R<u32>(h + offsetof(OcclusionHistory, history_index))) + offsetof(RenderTexture, write_view)));
            dispatch(R<u64>(globals + offsetof(RenderDevice, compute_shaders[14].shader)));
            set_uav(0);
            s15_ao_plain.fetch_add(1, std::memory_order_relaxed);
        } else {
            for (u32 k = 0; k < 4; ++k) {
                W<u64>(sp + offsetof(SceneStack, scratch_d[0]) + 8ull * k, GpuView(rd, R<u64>(rd + offsetof(RenderDevice, projector_textures) + 8ull * k)));
            }
            for (u32 k = 0; k < 4; ++k) {
                W<u64>(sp + offsetof(SceneStack, scratch_d[8]) + 8ull * k, R<u64>(rd + offsetof(RenderDevice, shadow_views) + 8ull * k));
            }
            W<u64>(sp + offsetof(SceneStack, scratch_d[0x10]), R<u64>(rd + offsetof(RenderDevice, masked_light_buffer_view)));
            W<u64>(sp + offsetof(SceneStack, scratch_d[0x12]), R<u64>(rd + offsetof(RenderDevice, decal_light_buffer_view)));
            W<u64>(sp + offsetof(SceneStack, scratch_d[0x14]), R<u64>(R<u64>(env2_texture + offsetof(TileTargets, tile_buffers)) + offsetof(TileBuffers, tile_word_view)));
            W<u64>(sp + offsetof(SceneStack, scratch_d[0x16]), 0);
            global_cbs();
            W<u64>(sp + offsetof(SceneStack, scratch_a[0]), R<u64>(h + offsetof(OcclusionHistory, constant_buffer)));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_constant_buffers)))(async_ctx, 0xc, 1, sp + offsetof(SceneStack, scratch_a[0]));
            if (R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, paused)) == 0) {
                if (R<u8>(Global(At::DefaultEnvParametersReady)) == 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(At::GuardAcquire))(Global(At::DefaultEnvParametersReady)) != 0) {
                    // the "_default_env" parameter set's id, looked up once (string TextDefaultEnv), released at exit like the engine's
                    const u32 hash = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64)>(Global(At::NameHash))(Global(At::TextDefaultEnv));
                    const u32 id = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(At::NameId))(Global(At::TextDefaultEnv), hash, 0xc, 0);
                    W<u32>(Global(At::DefaultEnvParametersName), id);
                    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::RegisterAtExit))(Global(At::DestroyNameText), Global(At::DefaultEnvParametersName), Global(At::ProgramHandle));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::GuardRelease))(Global(At::DefaultEnvParametersReady));
                }
                const u64 record = R<u64>(Global(At::NameObjects) + sizeof(NameEntry) * R<u32>(Global(At::DefaultEnvParametersName)));
                u64 chosen = NativeGuest::ThreadLoads() ? record : 0;
                if ((R<u16>(record + offsetof(CountedObject, state_bits)) & 4) != 0) {
                    chosen = record;
                }
                const u64 parameters = R<u64>(chosen + offsetof(ViewEnvironment, settings));
                const float amplitude = R<float>(parameters + offsetof(EnvironmentSettings, occlusion_noise_amplitude));
                const float x = static_cast<float>(R<u32>(h + offsetof(OcclusionHistory, noise_frame))) * R<float>(parameters + offsetof(EnvironmentSettings, occlusion_noise_speed));
                const float y = x * R<float>(Global(At::Number0_033));
                using SinFn = float(PS4_SYSV_ABI*)(float, u32, u32);
                const float half = R<float>(Global(At::Number0_5_10));
                W<float>(h + offsetof(OcclusionHistory, noise), reinterpret_cast<SinFn>(Global(At::LibQuarterSine))(x * R<float>(Global(At::Number0_0495)), 0, 0) * amplitude + half);
                W<float>(h + offsetof(OcclusionHistory, noise[1]), reinterpret_cast<SinFn>(Global(At::LibQuarterSine))(half + y, 0, 0) * amplitude + half);
                W<u32>(h + offsetof(OcclusionHistory, noise_frame), R<u32>(h + offsetof(OcclusionHistory, noise_frame)) + 1);
                s15_jitter.fetch_add(1, std::memory_order_relaxed);
            }
            UpdateBuffer(async_ctx, R<u64>(h + offsetof(OcclusionHistory, constant_buffer)), h + offsetof(OcclusionHistory, noise));
            set_uav(R<u64>(history(R<u32>(h + offsetof(OcclusionHistory, history_index))) + offsetof(RenderTexture, write_view)));
            W<u64>(sp + offsetof(SceneStack, scratch_d[0x16]), R<u64>(history(R<u32>(h + offsetof(OcclusionHistory, history_index)) ^ 1) + offsetof(RenderTexture, shader_view)));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_shader_views)))(async_ctx, 0, 12, sp + offsetof(SceneStack, scratch_d[0]));
            u32 shader = 0x13;
            if ((shadowed >> 32) == 0 && static_cast<u32>(shadowed) - 1 < 4) {
                shader = static_cast<u32>(shadowed) + 0xe;
            }
            dispatch(R<u64>(globals + offsetof(RenderDevice, compute_shaders) + sizeof(ShaderSlot) * shader));
            set_uav(0);
            W<u64>(sp + offsetof(SceneStack, scratch_d[0]), 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(async_ctx, offsetof(ContextFunctions, set_shader_views)))(async_ctx, 0, 1, sp + offsetof(SceneStack, scratch_d[0]));
            s15_ao_shadowed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(async_ctx, offsetof(ContextFunctions, wait_for_dispatches)))(async_ctx);
    const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(async_ctx, offsetof(ContextFunctions, signal_label)))(async_ctx);
    LabelWait(label);
    c->r13 = rd;
    c->r8 = view;
    s15_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::AmbientOcclusionEnd);
}

u64 PS4_SYSV_ABI ForwardPasses(GuestHooks::MidContext* c) {
    // The stage starts right after the engine's shadow-view compute call: the engine makes that call itself, with its own five
    // arguments (a hand-written copy here dropped the fifth, the view). The engine copies the view from r8 into rbx before the call
    // and keeps it there: r8 is set by the previous stage on our path (its c->r8) or by the engine's own code on its path.
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    const u64 env_texture = R<u64>(sp + offsetof(SceneStack, tile_targets));
    const auto lod_bias = [&] {
        if (R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
            const float bias = R<u32>(Global(At::ParityBit)) != 0 ? R<float>(Global(At::Number0_5_10)) : R<float>(Global(At::NumberMinus0_5_20));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::ProLodBias))(R<u64>(rd + offsetof(RenderDevice, context)), bias);
        }
    };
    lod_bias();
    const u64 env = R<u64>(sp + offsetof(SceneStack, main_targets));
    const u64 first = R<u64>(R<u64>(sp + offsetof(SceneStack, pass_value_f)));
    const u64 velocity = R<u64>(R<u64>(rd + offsetof(RenderDevice, velocity_targets) + 8ull * R<u32>(rd + offsetof(RenderDevice, velocity_index))) + offsetof(RenderTexture, target_view));
    SetDefaultRasterizer(rd);
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[5]), 0);
    const auto forward = [&](u64 depth_field, u64 list) {
        SetBlend(rd, offsetof(RenderDevice, blend_states));
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(ctx + offsetof(GraphicsContext, target_count), 6);
        W<u64>(ctx + offsetof(GraphicsContext, target_views), first);
        std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[1])), reinterpret_cast<const void*>(env + offsetof(TargetSet, target_views)), sizeof(u64) * 4);
        W<u64>(ctx + offsetof(GraphicsContext, target_views[5]), velocity);
        std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[6])), 0, 0x10);
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + depth_field));
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(At::ForwardList))(rd, env_texture, view, list, 0);
        s16_forward.fetch_add(1, std::memory_order_relaxed);
    };
    if (R<u32>(view + offsetof(RenderView, prepass_draws.count)) != 0) {
        forward(offsetof(DepthTarget, depth_view), R<u64>(sp + offsetof(SceneStack, prepass_draws)));
    }
    if (R<u32>(view + offsetof(RenderView, sorted_batches[0].count)) != 0) {
        forward(offsetof(DepthTarget, target_view), R<u64>(sp + offsetof(SceneStack, sorted_batches)));
    }
    W<u64>(sp + offsetof(SceneStack, view), view);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    reinterpret_cast<Call2>(Global(At::EnvFinish))(R<u64>(rd + offsetof(RenderDevice, depth_copy)), R<u64>(rd + offsetof(RenderDevice, context)));
    {
        const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, frame_memory)), 8, 0x40);
        W<u64>(label, 0x11);
        NativeDraw::GraphicsLabelFence(label & 0xfffffffff8ull);
        W<u64>(sp + offsetof(SceneStack, pass_value_g), label);
    }
    const u64 current = R<u64>(rd + offsetof(RenderDevice, depth_copy));
    const u64 depth_view = R<u64>(R<u64>(current + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
    const u64 features = R<u64>(sp + offsetof(SceneStack, feature_bits));
    const u32 flags = R<u32>(R<u64>(sp + offsetof(SceneStack, environment)) + offsetof(ViewEnvironment, flags));
    W<u32>(sp + offsetof(SceneStack, pass_value_d), flags & 2);
    if ((flags & 2) == 0) {
        lod_bias();
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u32)>(Global(At::ForwardListWithTargets))(rd, env_texture, R<u64>(sp + offsetof(SceneStack, light_targets)), R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)),
                                                                                                  view, depth_view, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
        s16_fullscreen.fetch_add(1, std::memory_order_relaxed);
    }
    c->r13 = rd;
    c->r14 = depth_view;
    c->rbx = features;
    c->r12 = env_texture;
    c->r15 = view;
    s16_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::ForwardPassesEnd);
}

namespace {
/// The 4 shadow slots' light indices (S17a): -1, then each view light's index on the shadowed slot that holds the same light object.
void FogShadowSlots(u64 rd, u64 view, u64 out) {
    for (u32 k = 0; k < 4; ++k) {
        W<u32>(out + 4ull * k, 0xffffffffu);
    }
    const u32 lights = R<u32>(view + offsetof(RenderView, lights.count));
    for (u32 i = 0; i < lights; ++i) {
        const u64 slots = R<u64>(rd + offsetof(RenderDevice, shadowed_light_count));
        const u32 count = static_cast<u32>(slots);
        const u64 light = R<u64>(R<u64>(view + offsetof(RenderView, lights.data)) + offsetof(LightVolume, light) + sizeof(LightVolume) * static_cast<s32>(i));
        for (u32 s = 0; s < count; ++s) {
            const u64 record = R<u64>(rd + offsetof(RenderDevice, shadowed_lights[0].light_view) + sizeof(ShadowedLight) * R<u32>(rd + offsetof(RenderDevice, shadowed_light_ids) + 4ull * s));
            if (light == R<u64>(R<u64>(record + offsetof(RenderView, lights.data)) + offsetof(LightVolume, light))) {
                if (((static_cast<u32>(slots >> 32) >> (s & 31)) & 1) != 0) {
                    W<u32>(out + 4ull * s, i);
                    s17_lit_slots.fetch_add(1, std::memory_order_relaxed);
                }
                break;
            }
        }
    }
}
/// The fog constant block from the frame block and the view settings; `dst` stands for V + 0x310. Returns the sample count.
s32 FogBlock(u64 dst, u64 block, u64 settings, u32 shadowed) {
    const auto at = [&](u32 offset) { return dst + offset - offsetof(PostTargets, fog_constants); };
    std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(block), sizeof(FogBlockData));
    std::memcpy(reinterpret_cast<void*>(at(offsetof(PostTargets, fog_constants.fog_row))), reinterpret_cast<const void*>(settings + offsetof(EnvironmentSettings, fog_rows[0])), 0x10);
    std::memcpy(reinterpret_cast<void*>(at(offsetof(PostTargets, fog_constants.fog_second_row))), reinterpret_cast<const void*>(settings + offsetof(EnvironmentSettings, fog_second_row[0])), 0x10);
    W<u32>(at(offsetof(PostTargets, fog_constants.frame_sample_count)), R<u32>(settings + offsetof(EnvironmentSettings, fog_word)));
    std::memcpy(reinterpret_cast<void*>(at(offsetof(PostTargets, fog_constants.fog_third_row))), reinterpret_cast<const void*>(settings + offsetof(EnvironmentSettings, fog_third_row[0])), 0x10);
    {
        const u32 packed = R<u32>(settings + offsetof(EnvironmentSettings, fog_colour));
        const u32 lanes[4] = {R<u8>(settings + offsetof(EnvironmentSettings, fog_colour[2])), R<u8>(settings + offsetof(EnvironmentSettings, fog_colour[1])), packed, packed >> 24};
        for (u32 k = 0; k < 4; ++k) {
            const s32 value = static_cast<s32>(lanes[k] & R<u32>(Global(At::FogLaneMasks) + 4ull * k));
            W<float>(at(offsetof(PostTargets, fog_constants.colour)) + 4ull * k, static_cast<float>(value) * R<float>(Global(At::Number0_00392157_4) + 4ull * k));
        }
    }
    {
        const float x = R<float>(settings + offsetof(EnvironmentSettings, fog_direction)), y = R<float>(settings + offsetof(EnvironmentSettings, fog_direction[1])), z = R<float>(settings + offsetof(EnvironmentSettings, fog_direction[2]));
        const float length = std::sqrt(y * y + x * x + z * z);
        float nx = 0.0f, ny = 0.0f, nz = 0.0f;
        u32 w = 0;
        if (static_cast<double>(length) > R<double>(Global(At::FogLengthFloor))) {
            const float inverse = R<float>(Global(At::ShadowClearDepth)) / length;
            nx = inverse * x;
            ny = inverse * y;
            nz = inverse * z;
            w = R<u32>(settings + offsetof(EnvironmentSettings, fog_last_word));
        }
        W<float>(at(offsetof(PostTargets, fog_constants.direction[0])), nx);
        W<float>(at(offsetof(PostTargets, fog_constants.direction[1])), ny);
        W<float>(at(offsetof(PostTargets, fog_constants.direction[2])), nz);
        W<u32>(at(offsetof(PostTargets, fog_constants.fog_last_word)), w);
    }
    const s32 samples = static_cast<s32>(R<float>(block + offsetof(FogBlockData, frame_sample_count)));
    W<s32>(at(offsetof(PostTargets, fog_constants.sample_count)), samples);
    W<u32>(at(offsetof(PostTargets, fog_constants.probe_count)), 0);
    W<u32>(at(offsetof(PostTargets, fog_constants.fog_second_word)), R<u32>(settings + offsetof(EnvironmentSettings, fog_second_word)));
    for (u32 k = 0; k < 4; ++k) {
        const bool on = (shadowed & R<u32>(Global(At::FogShadowMasks) + 4ull * k)) != 0;
        W<u32>(at(offsetof(PostTargets, fog_constants.slot_shadow_masks)) + 4ull * k, on ? R<u32>(Global(At::ShadowBlendFactors) + 4ull * k) : 0);
    }
    return samples;
}
bool FogVerifyOn() {
    static const bool on = Core::Diag::Text("TLG_VKB_RS_VERIFY", "").find("s17") != std::string_view::npos;
    return on;
}
std::atomic<u64> s17_verify_frames{0}, s17_verify_words{0}, s17_verify_differ{0}, s17_verify_first{0xffffffffull};
} // namespace

u64 PS4_SYSV_ABI FogConstants(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp, features = c->rbx, env_texture = c->r12, depth_view = c->r14;
    const bool debug = R<u32>(sp + offsetof(SceneStack, debug_picture)) != 0;
    if (FogVerifyOn()) {
        // ours from frame N against the engine's V + 0x310 of frame N, read before frame N + 1 writes it
        static std::vector<u8> ours(sizeof(FogBlockData));
        static u64 pending = 0;
        if (pending != 0) {
            for (u32 k = 0; k < sizeof(FogBlockData) / 4; ++k) {
                u32 a;
                std::memcpy(&a, ours.data() + 4 * k, 4);
                if (a != R<u32>(pending + offsetof(PostTargets, fog_constants) + 4ull * k)) {
                    s17_verify_differ.fetch_add(1, std::memory_order_relaxed);
                    if (offsetof(PostTargets, fog_constants) + 4 * k < s17_verify_first.load()) {
                        s17_verify_first.store(offsetof(PostTargets, fog_constants) + 4 * k);
                    }
                }
            }
            s17_verify_words.fetch_add(sizeof(FogBlockData) / 4, std::memory_order_relaxed);
            s17_verify_frames.fetch_add(1, std::memory_order_relaxed);
            pending = 0;
        }
        if ((features & 1) != 0 && !debug) {
            const u64 dst = reinterpret_cast<u64>(ours.data());
            FogBlock(dst, R<u64>(R<u64>(sp + offsetof(SceneStack, frame)) + offsetof(FrameData, view_values)), R<u64>(sp + offsetof(SceneStack, settings)), R<u32>(rd + offsetof(RenderDevice, shadow_slot_mask)));
            FogShadowSlots(rd, R<u64>(sp + offsetof(SceneStack, view)), dst + offsetof(FogBlockData, slot_lights));
            pending = R<u64>(env_texture + offsetof(TileTargets, post));
        }
        return 0;
    }
    W<u32>(sp + offsetof(SceneStack, pass_value_b), static_cast<u32>(features) & 1);
    s17_frames.fetch_add(1, std::memory_order_relaxed);
    if ((features & 1) == 0 || debug) {
        c->rcx = debug ? 1 : 0;
        c->rdx = 0;
        return Global(At::FogConstantsEnd);
    }
    W<u8>(sp + offsetof(SceneStack, pass_index), 0);
    W<u64>(sp + offsetof(SceneStack, pass_view), depth_view);
    UnbindTargets(rd, 0);
    const u64 frame = R<u64>(sp + offsetof(SceneStack, frame));
    FogShadowSlots(rd, R<u64>(sp + offsetof(SceneStack, view)), R<u64>(frame + offsetof(FrameData, view_values)) + offsetof(FogBlockData, slot_lights));
    {
        const u64 size = R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, width));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::SetShadowArea))(rd, static_cast<u32>(size), static_cast<u32>(size >> 32));
        const u64 shadow_size = R<u64>(rd + offsetof(RenderDevice, small_targets[0].width));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32, u32)>(Global(At::DownsampleDepth))(rd, R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_write_view)), R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)),
                                                                                         static_cast<u32>(shadow_size), static_cast<u32>(shadow_size >> 32));
    }
    const u64 env = R<u64>(env_texture);
    const u64 fog = R<u64>(env_texture + offsetof(TileTargets, post));
    const u64 settings = R<u64>(sp + offsetof(SceneStack, settings));
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(sp + offsetof(SceneStack, render_device), rd);
    W<u64>(sp + offsetof(SceneStack, pass_value_f), R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_shader_view)));
    W<u64>(sp + offsetof(SceneStack, shared_input_view), R<u64>(rd + offsetof(RenderDevice, shared_input_view)));
    W<u64>(sp + offsetof(SceneStack, pass_value_c), R<u64>(R<u64>(env + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)));
    W<u64>(sp + offsetof(SceneStack, scene_depth_view), R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)));
    W<u64>(sp + offsetof(SceneStack, light_buffer_view), R<u64>(rd + offsetof(RenderDevice, light_buffer_view)));
    const u32 shadowed = R<u32>(rd + offsetof(RenderDevice, shadow_slot_mask));
    W<u32>(sp + offsetof(SceneStack, pass_value_a), shadowed);
    W<u64>(sp + offsetof(SceneStack, input_view_b), R<u64>(R<u64>(env + offsetof(TargetSet, textures[3])) + offsetof(RenderTexture, shader_view)));
    W<u64>(sp + offsetof(SceneStack, input_view_a), R<u64>(R<u64>(R<u64>(env_texture + offsetof(TileTargets, target_sets[4])) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32)>(Global(At::SetUpOcclusionHistory))(fog + offsetof(PostTargets, occlusion_width), R<u32>(settings + offsetof(EnvironmentSettings, occlusion_quality)));
    W<u32>(ctx + offsetof(GraphicsContext, target_count), 1);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), 0, 0x40);
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), 0);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
    W<u64>(sp + offsetof(SceneStack, second_target_view), ctx + offsetof(GraphicsContext, target_views[1]));
    W<u64>(sp + offsetof(SceneStack, first_target_view), ctx + offsetof(GraphicsContext, target_views));
    const s32 samples = FogBlock(fog + offsetof(PostTargets, fog_constants), R<u64>(frame + offsetof(FrameData, view_values)), settings, shadowed);
    W<s32>(sp + offsetof(SceneStack, samples), samples);
    UpdateBuffer(ctx, R<u64>(fog + offsetof(PostTargets, fog_constant_buffer)), fog + offsetof(PostTargets, fog_constants));
    c->r13 = ctx;
    c->r14 = fog;
    c->rbx = static_cast<u32>(samples);
    s17_fog.fetch_add(1, std::memory_order_relaxed);
    return FogPasses(c); // this place takes no hook (a branch right behind it)
}

namespace {
/// Drops a 64-bit counted engine object in `slot` (virtual + 0x10 on the last reference) and clears the slot.
void ReleaseSlot64(u64 slot) {
    const u64 object = R<u64>(slot);
    if (object == 0) {
        return;
    }
    if (__atomic_fetch_sub(reinterpret_cast<u64*>(object + offsetof(GraphicsObject, references)), 1ull, __ATOMIC_SEQ_CST) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    }
    W<u64>(slot, 0);
}
/// The fog tile texture (w x h) with its render target view, and the tile buffer with its SRV and UAV.
void FogTileResources(u64 rd, u64 sp, u64 fog, u32 w, u32 h, u32 tiles) {
    const u64 texture = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(RenderTexture));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::LightBufferConstruct))(texture);
    std::memset(reinterpret_cast<void*>(texture + offsetof(RenderTexture, cleared_words)), 0, offsetof(RenderTexture, height) + sizeof(u64) - offsetof(RenderTexture, cleared_words));
    std::memset(reinterpret_cast<void*>(texture + offsetof(RenderTexture, texture)), 0, offsetof(RenderTexture, target_view) - offsetof(RenderTexture, texture));
    W<u64>(texture, Global(At::CloudObjectFunctions));
    W<u64>(texture + offsetof(RenderTexture, target_view), 0);
    W<u64>(fog + offsetof(PostTargets, fog_tiles), texture);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32, u32, u64, u64, u64, u64, u64, u64, u64)>(Global(At::TargetInit))(texture, w, h, 0, 1, 0xa8, 0x3d, 0x3d,
                                                                                                                         0, 1, 1, 0, 0);
    const u64 resource = R<u64>(texture + offsetof(RenderTexture, texture));
    const u64 view = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(GraphicsView));
    W<u64>(view + offsetof(GraphicsView, references), 1);
    W<u32>(view + offsetof(GraphicsView, kind), 0x16);
    W<u64>(view + offsetof(GraphicsView, id), __atomic_fetch_add(reinterpret_cast<u64*>(Global(At::GraphicsObjectIds)), 1ull, __ATOMIC_SEQ_CST));
    W<u64>(view + offsetof(GraphicsView, owner_link), 0);
    W<u64>(view + offsetof(GraphicsView, unset_word), 0xffffffff00000000ull);
    __atomic_fetch_add(reinterpret_cast<u64*>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, live_views)), 1ull, __ATOMIC_SEQ_CST);
    std::memset(reinterpret_cast<void*>(view + offsetof(GraphicsView, texture)), 0, 0x10);
    W<u64>(view, Global(At::SampledViewFunctions));
    W<u64>(view + offsetof(GraphicsView, texture), resource);
    __atomic_fetch_add(reinterpret_cast<u64*>(resource + offsetof(GraphicsObject, references)), 1ull, __ATOMIC_SEQ_CST);
    W<u64>(view + offsetof(GraphicsView, format), 0x40000003dull);
    W<u32>(view + offsetof(GraphicsView, first_layer), 0);
    W<u64>(view + offsetof(GraphicsView, more_format), R<u64>(sp + offsetof(SceneStack, scratch_d[0])));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ViewDescriptionInit))(view);
    W<u64>(texture + offsetof(RenderTexture, target_view), view);
    ReleaseSlot64(fog + offsetof(PostTargets, fog_tile_buffer));
    ReleaseSlot64(fog + offsetof(PostTargets, fog_tile_input_view));
    ReleaseSlot64(fog + offsetof(PostTargets, fog_tile_write_view));
    const u32 bytes = tiles * 0x20;
    W<u32>(sp + offsetof(SceneStack, scratch_b[0]), 0x40);
    W<u32>(sp + offsetof(SceneStack, scratch_b[1]), 1);
    W<u32>(sp + offsetof(SceneStack, scratch_c[0]), 0x40);
    W<u32>(sp + offsetof(SceneStack, scratch_c[1]), 1);
    W<u32>(sp + offsetof(SceneStack, scratch_b[2]), 0);
    W<u32>(sp + offsetof(SceneStack, scratch_c[2]), 0);
    W<u32>(sp + offsetof(SceneStack, scratch_a[0]), bytes);
    W<u32>(sp + offsetof(SceneStack, scratch_a[5]), 1);
    W<u32>(sp + offsetof(SceneStack, scratch_c[3]), bytes);
    std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[1])), reinterpret_cast<const void*>(Global(At::FogTileBufferDescription)), 0x10);
    W<u32>(sp + offsetof(SceneStack, scratch_b[3]), bytes);
    W<u32>(sp + offsetof(SceneStack, scratch_c[4]), 0);
    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::CreateBuffer))(R<u64>(rd + offsetof(RenderDevice, graphics_device)), sp + offsetof(SceneStack, scratch_a[0]), 0, fog + offsetof(PostTargets, fog_tile_buffer));
    const auto failed = [&](s32 hr, u32 line) {
        if (hr < 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32, s32)>(Global(At::FormatText))(sp + offsetof(SceneStack, scratch_d[0]), Global(At::TextFailureFormat), Global(At::TextDTricoEngineAnzuEngineSrcRenderDevSSAOCpp), line, hr);
            s17b_errors.fetch_add(1, std::memory_order_relaxed);
        }
    };
    failed(reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::CreateShaderView))(R<u64>(fog + offsetof(PostTargets, fog_tile_buffer)), sp + offsetof(SceneStack, scratch_b[0]), fog + offsetof(PostTargets, fog_tile_input_view)), 0x209);
    failed(reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::CreateOutputView))(R<u64>(fog + offsetof(PostTargets, fog_tile_buffer)), sp + offsetof(SceneStack, scratch_c[0]), fog + offsetof(PostTargets, fog_tile_write_view)), 0x20a);
    s17b_rebuilds.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI FogPasses(GuestHooks::MidContext* c) {
    const u64 g = c->r13, fog = c->r14, sp = c->rsp;
    const s32 samples = static_cast<s32>(c->rbx);
    const u64 rd = R<u64>(sp + offsetof(SceneStack, render_device));
    using Set = void(PS4_SYSV_ABI*)(u64, u32, u32, u64);
    using SetUav = void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64);
    using SetCs = void(PS4_SYSV_ABI*)(u64, u64, u64, u64);
    using Dispatch = void(PS4_SYSV_ABI*)(u64, u32, u32, u32);
    const auto srvs = [&](u32 count, u64 list) { reinterpret_cast<Set>(Vcall(g, offsetof(ContextFunctions, set_shader_views)))(g, 0, count, list); };
    const auto uavs = [&](u32 count, u64 list) { reinterpret_cast<SetUav>(Vcall(g, offsetof(ContextFunctions, set_write_views)))(g, 0, count, list, 0); };
    const auto shader = [&](u64 cs) { reinterpret_cast<SetCs>(Vcall(g, offsetof(ContextFunctions, set_compute_shader)))(g, cs, 0, 0); };
    const auto dispatch = [&](u32 x, u32 y) { reinterpret_cast<Dispatch>(Vcall(g, offsetof(ContextFunctions, dispatch_with_fence)))(g, x, y, 1); };
    if (samples > 0) {
        const u32 screen = R<u32>(Global(At::DisplaySize));
        const u32 w = (screen >> 1) & 0x7fff, h = screen >> 17;
        const u32 tiles_x = (w + 0x1f) >> 5, tiles_y = (h + 0x1f) >> 5;
        W<u32>(sp + offsetof(SceneStack, tiles_across), tiles_x);
        W<u32>(sp + offsetof(SceneStack, tiles_down), tiles_y);
        const u64 tile = R<u64>(fog + offsetof(PostTargets, fog_tiles));
        if (tile == 0 || R<u32>(tile + offsetof(RenderTexture, width)) != w || R<u32>(tile + offsetof(RenderTexture, height)) != h) {
            FogTileResources(rd, sp, fog, w, h, tiles_x * tiles_y);
        }
        W<u64>(sp + offsetof(SceneStack, fog_write_view), fog + offsetof(PostTargets, fog_tile_write_view));
        W<u64>(sp + offsetof(SceneStack, projector_count), fog + offsetof(PostTargets, fog_tile_input_view));
        W<u64>(sp + offsetof(SceneStack, scratch_b[0]), R<u64>(fog + offsetof(PostTargets, fog_constant_buffer)));
        reinterpret_cast<Set>(Vcall(g, offsetof(ContextFunctions, set_constant_buffers)))(g, 2, 1, sp + offsetof(SceneStack, scratch_b[0]));
        W<u64>(sp + offsetof(SceneStack, scratch_d[0]), R<u64>(sp + offsetof(SceneStack, pass_value_f)));
        W<u64>(sp + offsetof(SceneStack, scratch_d[2]), R<u64>(sp + offsetof(SceneStack, pass_value_c)));
        std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[4])), reinterpret_cast<const void*>(fog + offsetof(PostTargets, lookup_views)), 0x10);
        W<u64>(sp + offsetof(SceneStack, scratch_d[8]), 0);
        srvs(5, sp + offsetof(SceneStack, scratch_d[0]));
        W<u64>(sp + offsetof(SceneStack, scratch_a[0]), R<u64>(R<u64>(fog + offsetof(PostTargets, fog_tiles)) + offsetof(RenderTexture, write_view)));
        W<u64>(sp + offsetof(SceneStack, scratch_a[2]), R<u64>(fog + offsetof(PostTargets, fog_tile_write_view)));
        uavs(2, sp + offsetof(SceneStack, scratch_a[0]));
        shader(R<u64>(rd + offsetof(RenderDevice, compute_shaders[129].shader)));
        dispatch(tiles_x, tiles_y);
        W<u64>(sp + offsetof(SceneStack, scratch_a[2]), 0);
        W<u64>(sp + offsetof(SceneStack, scratch_d[8]), R<u64>(fog + offsetof(PostTargets, fog_tile_input_view)));
        uavs(2, sp + offsetof(SceneStack, scratch_a[0]));
        srvs(5, sp + offsetof(SceneStack, scratch_d[0]));
        shader(R<u64>(rd + offsetof(RenderDevice, compute_shaders[128].shader)));
        dispatch((((w + 1) >> 1) + 7) >> 3, (((h + 1) >> 1) + 7) >> 3);
        std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), 0, sizeof(u64) * 5);
        srvs(5, sp + offsetof(SceneStack, scratch_d[0]));
        std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[0])), 0, 0x10);
        uavs(2, sp + offsetof(SceneStack, scratch_a[0]));
        s17b_march.fetch_add(1, std::memory_order_relaxed);
    }
    const auto viewport_of = [&](u64 object) { Viewport(rd, R<u32>(object + offsetof(RenderTexture, width)), R<u32>(object + offsetof(RenderTexture, height))); };
    const auto one_target = [&](u64 target) {
        W<u32>(g + offsetof(GraphicsContext, target_count), 1);
        W<u64>(g + offsetof(GraphicsContext, target_views), target);
        std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
        W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
        W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
    };
    const u64 tile_view = R<u64>(fog + offsetof(PostTargets, fog_tiles)) != 0 ? R<u64>(R<u64>(fog + offsetof(PostTargets, fog_tiles)) + offsetof(RenderTexture, shader_view)) : 0;
    // the half-res pass
    W<u64>(g + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(fog + offsetof(PostTargets, fog_constant_buffer)));
    W<u64>(g + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(fog + offsetof(PostTargets, fog_constant_buffer)));
    viewport_of(R<u64>(fog + offsetof(PostTargets, fog_textures[0])));
    one_target(R<u64>(R<u64>(fog + offsetof(PostTargets, fog_textures[0])) + offsetof(RenderTexture, target_view)));
    if (R<u64>(g + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
        W<u64>(g + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
        W<u8>(g + offsetof(GraphicsContext, rasterizer_changed), 1);
    }
    SetBlend(rd, offsetof(RenderDevice, blend_states));
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states), 0);
    W<u64>(g + offsetof(GraphicsContext, vertex_layout), 0);
    Topology(rd, 5);
    SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[68].shader)), 1);
    SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[97].shader)), 2);
    W<u64>(sp + offsetof(SceneStack, projector_count), tile_view);
    {
        const u64 inputs[9] = {R<u64>(sp + offsetof(SceneStack, pass_value_f)), R<u64>(sp + offsetof(SceneStack, pass_value_c)), tile_view, R<u64>(sp + offsetof(SceneStack, input_view_a)), R<u64>(sp + offsetof(SceneStack, input_view_b)), R<u64>(sp + offsetof(SceneStack, shared_input_view)), R<u64>(sp + offsetof(SceneStack, light_buffer_view)), 0,
                               R<u64>(sp + offsetof(SceneStack, scene_depth_view))};
        std::memcpy(reinterpret_cast<void*>(g + offsetof(GraphicsContext, pixel_shader_views)), inputs, sizeof(inputs));
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(g, 3, 0);
    W<u32>(g + offsetof(GraphicsContext, target_count), 1);
    std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views)), 0, 0x40);
    W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
    W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
    // the two blurs
    {
        const u64 half = R<u64>(fog + offsetof(PostTargets, fog_textures[0])), blur = R<u64>(fog + offsetof(PostTargets, fog_textures[1]));
        const u32 x = (R<u32>(half + offsetof(RenderTexture, width)) + 7) >> 3, y = (R<u32>(half + offsetof(RenderTexture, height)) + 7) >> 3;
        W<u64>(sp + offsetof(SceneStack, scratch_c[0]), 0);
        uavs(1, sp + offsetof(SceneStack, scratch_c[0]));
        W<u64>(sp + offsetof(SceneStack, scratch_d[0]), R<u64>(half + offsetof(RenderTexture, shader_view)));
        W<u64>(sp + offsetof(SceneStack, scratch_d[2]), R<u64>(half + offsetof(RenderTexture, shader_view)));
        srvs(2, sp + offsetof(SceneStack, scratch_d[0]));
        W<u64>(sp + offsetof(SceneStack, scratch_c[0]), R<u64>(blur + offsetof(RenderTexture, write_view)));
        uavs(1, sp + offsetof(SceneStack, scratch_c[0]));
        shader(R<u64>(rd + offsetof(RenderDevice, compute_shaders[62].shader)));
        dispatch(x, y);
        W<u64>(sp + offsetof(SceneStack, scratch_c[0]), 0);
        uavs(1, sp + offsetof(SceneStack, scratch_c[0]));
        W<u64>(sp + offsetof(SceneStack, scratch_d[0]), R<u64>(blur + offsetof(RenderTexture, shader_view)));
        W<u64>(sp + offsetof(SceneStack, scratch_d[2]), R<u64>(blur + offsetof(RenderTexture, shader_view)));
        srvs(2, sp + offsetof(SceneStack, scratch_d[0]));
        W<u64>(sp + offsetof(SceneStack, scratch_c[0]), R<u64>(half + offsetof(RenderTexture, write_view)));
        uavs(1, sp + offsetof(SceneStack, scratch_c[0]));
        shader(R<u64>(rd + offsetof(RenderDevice, compute_shaders[63].shader)));
        dispatch(x, y);
        shader(0);
        W<u64>(sp + offsetof(SceneStack, scratch_c[0]), 0);
        uavs(1, sp + offsetof(SceneStack, scratch_c[0]));
        std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), 0, 0x10);
        srvs(2, sp + offsetof(SceneStack, scratch_d[0]));
    }
    // the composite
    viewport_of(R<u64>(fog + offsetof(PostTargets, fog)));
    one_target(R<u64>(R<u64>(fog + offsetof(PostTargets, fog)) + offsetof(RenderTexture, target_view)));
    {
        const u64 inputs[9] = {R<u64>(sp + offsetof(SceneStack, pass_value_f)), R<u64>(sp + offsetof(SceneStack, pass_value_c)), tile_view, R<u64>(sp + offsetof(SceneStack, input_view_a)), R<u64>(sp + offsetof(SceneStack, input_view_b)), R<u64>(sp + offsetof(SceneStack, shared_input_view)), R<u64>(sp + offsetof(SceneStack, light_buffer_view)),
                               R<u64>(R<u64>(fog + offsetof(PostTargets, fog_textures[0])) + offsetof(RenderTexture, shader_view)), R<u64>(sp + offsetof(SceneStack, scene_depth_view))};
        std::memcpy(reinterpret_cast<void*>(g + offsetof(GraphicsContext, pixel_shader_views)), inputs, sizeof(inputs));
    }
    SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[68].shader)), 1);
    {
        const u32 index = samples > 0 ? (0x62u | (R<u32>(sp + offsetof(SceneStack, pass_value_a)) != 0 ? 1u : 0u)) : 100u;
        SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders) + sizeof(ShaderSlot) * index), 2);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(g, 3, 0);
    std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(u64) * 9);
    W<u64>(g + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
    W<u64>(g + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
    {
        const u64 env = R<u64>(sp + offsetof(SceneStack, main_targets));
        Viewport(rd, R<u32>(env + offsetof(TargetSet, width)), R<u32>(env + offsetof(TargetSet, height)));
    }
    c->r13 = rd;
    c->r14 = R<u64>(sp + offsetof(SceneStack, pass_view));
    c->rbx = R<u64>(sp + offsetof(SceneStack, feature_bits));
    c->r12 = R<u64>(sp + offsetof(SceneStack, tile_targets));
    c->rcx = R<u8>(sp + offsetof(SceneStack, pass_index));
    c->rdx = 1;
    s17b_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::FogConstantsEnd);
}

u64 PS4_SYSV_ABI FogApply(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp, e = c->r12, depth_view = c->r14;
    const u32 features = static_cast<u32>(c->rbx);
    const bool debug = static_cast<u8>(c->rcx) != 0;
    W<u32>(sp + offsetof(SceneStack, pass_value_c), static_cast<u32>(c->rdx));
    s18a_frames.fetch_add(1, std::memory_order_relaxed);
    if ((features & 0x41) == 0 || debug) {
        reinterpret_cast<Call2>(Global(At::CopyLightingToSpareTarget))(rd, R<u64>(R<u64>(sp + offsetof(SceneStack, light_targets)) + offsetof(TargetSet, textures)));
        return Global(At::FogApplyEnd);
    }
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
        W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
        W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
    }
    {
        const u64 target = R<u64>(R<u64>(sp + offsetof(SceneStack, light_targets)) + offsetof(TargetSet, textures));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::MakeSpareTarget))(rd, R<u32>(target + offsetof(RenderTexture, width)), R<u32>(target + offsetof(RenderTexture, height)));
    }
    const auto pair = [&](u64 slot, u64 value) {
        W<u64>(slot, value);
        W<u64>(ItemAt<u64>(slot, 1), 0);
    };
    const u64 e1 = R<u64>(R<u64>(R<u64>(e + offsetof(TileTargets, target_sets[1])) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view));
    pair(sp + offsetof(SceneStack, input_view_b), R<u64>(rd + offsetof(RenderDevice, scene_copy_target)));
    pair(sp + offsetof(SceneStack, shared_input_view), R<u64>(R<u64>(e + offsetof(TileTargets, target_sets[2])) + offsetof(TargetSet, target_views)));
    pair(sp + offsetof(SceneStack, pass_value_a), R<u64>(R<u64>(R<u64>(sp + offsetof(SceneStack, main_targets)) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)));
    pair(sp + offsetof(SceneStack, scene_depth_view), R<u64>(R<u64>(R<u64>(e + offsetof(TileTargets, volume_list)) + offsetof(VolumeList, texture)) + offsetof(RenderTexture, shader_view)));
    W<u64>(sp + offsetof(SceneStack, pass_value_f), e1);
    W<u64>(sp + offsetof(SceneStack, depth_view), depth_view);
    std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, clear_value[0])), 0, 0x10);
    const u64 settings = R<u64>(sp + offsetof(SceneStack, settings));
    const u64 v140 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures)));
    const u64 v148 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures[1])));
    const u32 key_bits = R<u32>(sp + offsetof(SceneStack, features));
    W<u64>(sp + offsetof(SceneStack, scratch_d[0]), Global(At::LightingVariantCallback));
    W<u32>(sp + offsetof(SceneStack, scratch_d[2]), key_bits);
    W<u32>(sp + offsetof(SceneStack, scratch_d[3]), 1);
    SetBlend(rd, offsetof(RenderDevice, blend_states));
    SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[1]), 0);
    W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), 0);
    Topology(rd, 5);
    W<u32>(ctx + offsetof(GraphicsContext, target_count), 2);
    W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(sp + offsetof(SceneStack, shared_input_view)));
    W<u64>(ctx + offsetof(GraphicsContext, target_views[1]), R<u64>(sp + offsetof(SceneStack, input_view_b)));
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[2])), 0, sizeof(u64) * 6);
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), 0);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
    if (R<u64>(ctx + offsetof(GraphicsContext, pixel_samplers[10])) != R<u64>(rd + offsetof(RenderDevice, fog_sampler))) {
        W<u64>(ctx + offsetof(GraphicsContext, pixel_samplers[10]), R<u64>(rd + offsetof(RenderDevice, fog_sampler)));
        W<u8>(ctx + offsetof(GraphicsContext, changed_samplers), R<u8>(ctx + offsetof(GraphicsContext, changed_samplers)) | 4);
    }
    {
        const u64 fog_view = R<u32>(sp + offsetof(SceneStack, pass_value_b)) != 0 ? R<u64>(R<u64>(R<u64>(e + offsetof(TileTargets, post)) + offsetof(PostTargets, fog)) + offsetof(RenderTexture, shader_view)) : 0;
        const u64 inputs[10] = {e1, depth_view, R<u64>(sp + offsetof(SceneStack, pass_value_a)), R<u64>(sp + offsetof(SceneStack, scene_depth_view)), v140, v148, R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)), fog_view,
                                R<u64>(rd + offsetof(RenderDevice, shared_input_view)), R<u64>(R<u64>(R<u64>(e) + offsetof(TargetSet, textures[3])) + offsetof(RenderTexture, shader_view))};
        std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, pixel_shader_views)), inputs, sizeof(inputs));
    }
    u64 key = sp + offsetof(SceneStack, scratch_d[0]);
    if (R<u8>(rd + offsetof(RenderDevice, hdr_output)) != 0) {
        W<u64>(sp + offsetof(SceneStack, scratch_a[0]), Global(At::LightingVariantCallback));
        W<u32>(sp + offsetof(SceneStack, scratch_a[2]), key_bits | 0x200);
        W<u32>(sp + offsetof(SceneStack, scratch_a[3]), 1);
        key = sp + offsetof(SceneStack, scratch_a[0]);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64)>(Global(At::SetShaderVariant))(rd + offsetof(RenderDevice, shader_variants), ctx, 1, key);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(ctx, 3, 0);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(u64) * 10);
    W<u64>(sp + offsetof(SceneStack, light_targets), R<u64>(e + offsetof(TileTargets, target_sets[2])));
    s18a_applied.fetch_add(1, std::memory_order_relaxed);
    return Global(At::FogApplyEnd);
}

u64 PS4_SYSV_ABI LateDecals(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp;
    const u64 view = R<u64>(sp + offsetof(SceneStack, view));
    s18b_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(sp + offsetof(SceneStack, has_late_draws)) != 0) {
        if (R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
            const float bias = R<u32>(Global(At::ParityBit)) != 0 ? R<float>(Global(At::Number0_5_10)) : R<float>(Global(At::NumberMinus0_5_20));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::ProLodBias))(R<u64>(rd + offsetof(RenderDevice, context)), bias);
        }
        const u64 d = reinterpret_cast<Call2>(Global(At::DefaultEnvTexture))(rd, R<u64>(view + offsetof(RenderView, output)));
        const u64 object = R<u64>(view + offsetof(RenderView, output));
        W<u64>(sp + offsetof(SceneStack, pass_value_f), d);
        W<u64>(sp + offsetof(SceneStack, pass_value_b), object);
        Viewport(rd, R<u32>(object + offsetof(ViewOutput, width)), R<u32>(object + offsetof(ViewOutput, height)));
        UnbindTargets(rd, 0);
        std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), reinterpret_cast<const void*>(Global(At::ShadowBlendFactors)), 0x10);
        const u64 d4 = R<u64>(d + offsetof(TileTargets, target_sets[4]));
        const u64 previous_depth = R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, depth_view));
        const u64 previous_depth_view = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::ClearRtv))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(d4 + offsetof(TargetSet, target_views)), sp + offsetof(SceneStack, scratch_d[0]));
        if (R<u8>(view + offsetof(RenderView, cascade_count)) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(At::SunShadowMask))(rd, d4, previous_depth, previous_depth_view, view);
            s18b_shadow_mask.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 i = 0; i < R<u32>(rd + offsetof(RenderDevice, shadowed_light_count)); ++i) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32, u64)>(Global(At::SunShadowMaskFiltered))(rd, view, d4, previous_depth, previous_depth_view,
                                                                                                    R<u32>(rd + offsetof(RenderDevice, shadowed_light_ids) + 4ull * i), 1);
            s18b_boxes.fetch_add(1, std::memory_order_relaxed);
        }
        {
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u32>(ctx + offsetof(GraphicsContext, target_count), 1);
            W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(R<u64>(sp + offsetof(SceneStack, light_targets)) + offsetof(TargetSet, target_views)));
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
            W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(ctx + offsetof(GraphicsContext, depth_view), previous_depth);
            W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        }
        SetDefaultRasterizer(rd);
        SetBlend(rd, offsetof(RenderDevice, blend_states));
        if (R<u32>(view + offsetof(RenderView, late_draws.count)) != 0 || R<u32>(view + offsetof(RenderView, draw_lists[DrawList::late_transparent].count)) != 0) {
            const u64 d0 = R<u64>(d);
            W<u64>(sp + offsetof(SceneStack, scene_depth_view), d0);
            const u64 settings = R<u64>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, settings));
            const u64 probe = R<u64>(R<u64>(R<u64>(d + offsetof(TileTargets, volume_list)) + offsetof(VolumeList, texture)) + offsetof(RenderTexture, shader_view));
            W<u64>(sp + offsetof(SceneStack, pass_value_a), probe);
            const u64 current_depth_view = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
            const u64 v140 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures)));
            W<u64>(sp + offsetof(SceneStack, input_view_b), view + offsetof(RenderView, late_draws));
            const u64 v148 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures[1])));
            W<u64>(sp + offsetof(SceneStack, light_buffer_view), current_depth_view);
            W<u64>(sp + offsetof(SceneStack, shared_input_view), v148);
            SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
            const u64 inputs[5] = {R<u64>(rd + offsetof(RenderDevice, scene_copy_view)), current_depth_view, probe, v140, v148};
            std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[50])), inputs, sizeof(inputs));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(At::ForwardList))(rd, d, view, view + offsetof(RenderView, late_draws), 0);
            Viewport(rd, R<u32>(object + offsetof(ViewOutput, width)), R<u32>(object + offsetof(ViewOutput, height)));
            {
                const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
                W<u32>(ctx + offsetof(GraphicsContext, target_count), 4);
                W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(R<u64>(sp + offsetof(SceneStack, light_targets)) + offsetof(TargetSet, target_views)));
                std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[1])), reinterpret_cast<const void*>(d0 + offsetof(TargetSet, target_views)), 0x10);
                W<u64>(ctx + offsetof(GraphicsContext, target_views[3]), R<u64>(d0 + offsetof(TargetSet, target_views[2])));
                std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[4])), 0, sizeof(u64) * 4);
                W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
                W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, target_view)));
                W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
                std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, pixel_shader_views[50])), inputs, sizeof(inputs));
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(At::ForwardList))(rd, d, view, view + offsetof(RenderView, draw_lists[DrawList::late_transparent]), 2);
            std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[50])), 0, sizeof(u64) * 5);
            s18b_forward.fetch_add(1, std::memory_order_relaxed);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
        reinterpret_cast<Call2>(Global(At::EnvFinish))(R<u64>(rd + offsetof(RenderDevice, scene_depth)), R<u64>(rd + offsetof(RenderDevice, context)));
        s18b_depth_flag.fetch_add(1, std::memory_order_relaxed);
    }
    c->rcx = view;
    c->r12 = R<u64>(sp + offsetof(SceneStack, settings));
    c->r13 = rd;
    return Global(At::FogPassEnd);
}

u64 PS4_SYSV_ABI Transparents(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->rcx, sp = c->rsp;
    const u64 lights = R<u64>(sp + offsetof(SceneStack, light_targets));
    if (R<u32>(view + offsetof(RenderView, custom_items.count)) != 0) {
        if (!SetTargetList(rd, lights, R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)))) {
            return 0; // the engine's assert path
        }
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
            W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
            W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
        SetBlend(rd, offsetof(RenderDevice, blend_states[14]));
        const u64 env_texture = R<u64>(sp + offsetof(SceneStack, tile_targets));
        for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, custom_items.count)); ++i) {
            const u64 item = R<u64>(R<u64>(view + offsetof(RenderView, custom_items.data)) + 8ull * static_cast<s32>(i));
            if ((R<u8>(item + offsetof(CustomItem, stage_bits)) & 4) != 0) {
                // The engine's loop passes the view as the fourth argument; effect items read it.
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, u64)>(Vcall(item, offsetof(CustomItemFunctions, draw)))(item, 4, env_texture, view);
                s19_callbacks.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    W<u64>(rd + offsetof(RenderDevice, lighting_view), R<u32>(R<u64>(sp + offsetof(SceneStack, settings)) + offsetof(EnvironmentSettings, lighting_view_wanted)) != 0 ? R<u64>(R<u64>(lights + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)) : 0);
    const u64 async_ctx = R<u64>(sp + offsetof(SceneStack, async_context));
    LabelWait(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(async_ctx, offsetof(ContextFunctions, signal_label)))(async_ctx));
    reinterpret_cast<Call2>(Vcall(async_ctx, offsetof(ContextFunctions, wait_for_label)))(async_ctx, R<u64>(sp + offsetof(SceneStack, pass_value_g)));
    {
        const u64 jobs = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, modifier_manager));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForJobs))(jobs + offsetof(JobService, jobs));
        const u32 count = R<u32>(jobs + offsetof(JobService, jobs.count));
        for (u32 i = 0; i < count; ++i) {
            const u64 entry = R<u64>(R<u64>(jobs + offsetof(JobService, jobs.data)) + 8ull * i);
            if (R<u32>(entry + offsetof(FrameJob, kind)) == 2) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(entry, offsetof(RenderJobFunctions, run)))(entry, async_ctx, R<u64>(sp + offsetof(SceneStack, frame)));
                s19_gpu_jobs.fetch_add(1, std::memory_order_relaxed);
            }
        }
        u32 expected = 1;
        __atomic_compare_exchange_n(reinterpret_cast<u32*>(jobs + offsetof(JobService, jobs.lock)), &expected, 0u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    {
        const u32 flag = R<u32>(sp + offsetof(SceneStack, variant_features));
        W<u32>(sp + offsetof(SceneStack, pass_value_f), flag);
        const u32 bit2 = (R<u32>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, flags)) & 4) >> 2;
        const u32 fog_applied = (R<u32>(sp + offsetof(SceneStack, pass_value_c)) != 0 && bit2 == 0) ? 1 : 0;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64)>(Global(At::TransparentList))(rd, lights, R<u64>(sp + offsetof(SceneStack, tile_targets)), R<u64>(rd + offsetof(RenderDevice, depth_copy)),
                                                                                                            R<u64>(rd + offsetof(RenderDevice, scene_depth)), view, flag, bit2, fog_applied);
    }
    c->r13 = rd;
    c->r14 = view;
    c->r12 = R<u64>(sp + offsetof(SceneStack, tile_targets)); // the env set, read again later
    c->r15 = 0;
    s19_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::TransparentsEnd);
}

u64 PS4_SYSV_ABI TemporalResolve(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->r14, sp = c->rsp, e = c->r12;
    const u64 lights = R<u64>(sp + offsetof(SceneStack, light_targets));
    const u64 settings = R<u64>(sp + offsetof(SceneStack, settings));
    if (R<u32>(view + offsetof(RenderView, sorted_batches[1].count)) != 0) {
        if (R<u32>(lights + offsetof(TargetSet, count)) >= 9) {
            return 0; // the engine's assert path
        }
        SetTargetList(rd, lights, R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)));
        SetBlend(rd, offsetof(RenderDevice, blend_states));
        SetDefaultRasterizer(rd);
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
        const u64 probe = R<u64>(R<u64>(R<u64>(e + offsetof(TileTargets, volume_list)) + offsetof(VolumeList, texture)) + offsetof(RenderTexture, shader_view));
        const u64 v140 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures)));
        const u64 v148 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures[1])));
        const u64 inputs[5] = {0, 0, probe, v140, v148};
        std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[50])), inputs, sizeof(inputs));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(At::ForwardList))(rd, e, view, view + offsetof(RenderView, sorted_batches[1]), 0);
        s20_forward.fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
        const float bias = R<u32>(Global(At::ParityBit)) != 0 ? R<float>(Global(At::Number0_5_10)) : R<float>(Global(At::NumberMinus0_5_20));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::ProLodBias))(R<u64>(rd + offsetof(RenderDevice, context)), bias);
    }
    const bool resolve = (R<u32>(sp + offsetof(SceneStack, debug_picture)) == 0 && (R<u64>(sp + offsetof(SceneStack, feature_bits)) & 0x88) != 0) || R<float>(settings + offsetof(EnvironmentSettings, forced_resolve)) > 0.0f;
    if (resolve) {
        u64 out = R<u64>(e + offsetof(TileTargets, target_sets[1]));
        if (lights == out) {
            out = R<u64>(e + offsetof(TileTargets, target_sets[2]));
        }
        W<u64>(sp + offsetof(SceneStack, pass_value_g), out);
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
            W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
            W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetBlend(rd, offsetof(RenderDevice, blend_states));
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[1]), 0);
        W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), 0);
        Topology(rd, 5);
        const u64 v9 = R<u64>(e + offsetof(TileTargets, post));
        const u32 index = R<u32>(v9 + offsetof(PostTargets, history_index));
        const u64 current_depth_view = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
        W<u32>(ctx + offsetof(GraphicsContext, target_count), 2);
        W<u64>(ctx + offsetof(GraphicsContext, target_views), R<u64>(out + offsetof(TargetSet, target_views)));
        W<u64>(ctx + offsetof(GraphicsContext, target_views[1]), R<u64>(v9 + offsetof(PostTargets, post_targets[0].target_view) + sizeof(PostTarget) * (index ^ 1)));
        std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views[2])), 0, sizeof(u64) * 6);
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, depth_view)));
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        W<u64>(sp + offsetof(SceneStack, pass_value_c), current_depth_view);
        const u64 e0 = R<u64>(e);
        const u64 lit = R<u64>(R<u64>(lights + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view));
        const u64 previous_depth_view = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
        const u64 e0_20 = R<u64>(R<u64>(e0 + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view));
        const u64 probe = R<u64>(R<u64>(R<u64>(e + offsetof(TileTargets, volume_list)) + offsetof(VolumeList, texture)) + offsetof(RenderTexture, shader_view));
        W<u64>(sp + offsetof(SceneStack, shared_input_view), lit);
        W<u64>(sp + offsetof(SceneStack, pass_value_b), previous_depth_view);
        W<u64>(sp + offsetof(SceneStack, pass_value_a), e0_20);
        W<u64>(sp + offsetof(SceneStack, scene_depth_view), probe);
        const u64 v140 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures)));
        W<u64>(sp + offsetof(SceneStack, input_view_b), v140);
        const u64 v148 = GpuView(rd, R<u64>(settings + offsetof(EnvironmentSettings, other_textures[1])));
        const u64 history = R<u64>(v9 + offsetof(PostTargets, post_targets[0].shader_view) + sizeof(PostTarget) * index);
        const u64 motion = R<u64>(sp + offsetof(SceneStack, motion_texture)) != 0 ? GpuView(rd, R<u64>(sp + offsetof(SceneStack, motion_texture))) : 0;
        const u64 inputs[14] = {lit, previous_depth_view, e0_20, probe, v140, v148, current_depth_view, history, R<u64>(R<u64>(e0 + offsetof(TargetSet, textures[1])) + offsetof(RenderTexture, shader_view)),
                                R<u64>(R<u64>(e0 + offsetof(TargetSet, textures[2])) + offsetof(RenderTexture, shader_view)), motion, R<u64>(rd + offsetof(RenderDevice, caster_lists[0].view)), R<u64>(rd + offsetof(RenderDevice, item_buffer_views)), R<u64>(R<u64>(e + offsetof(TileTargets, tile_buffers)) + offsetof(TileBuffers, list_views))};
        std::memcpy(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), inputs, sizeof(inputs));
        u64 key = sp + offsetof(SceneStack, variant_callback);
        const bool hdr = R<u8>(rd + offsetof(RenderDevice, hdr_output)) != 0;
        const bool no_jitter = R<u32>(sp + offsetof(SceneStack, fixed_exposure)) != 0;
        if (hdr || no_jitter) {
            u32 bits = R<u32>(sp + offsetof(SceneStack, pass_value_f));
            if (hdr) {
                bits |= 0x200;
            }
            if (no_jitter) {
                bits &= ~0x40u;
            }
            W<u64>(sp + offsetof(SceneStack, scratch_d[0]), Global(At::LightingVariantCallback));
            W<u32>(sp + offsetof(SceneStack, scratch_d[2]), bits);
            W<u32>(sp + offsetof(SceneStack, scratch_d[3]), 1);
            key = sp + offsetof(SceneStack, scratch_d[0]);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64)>(Global(At::SetShaderVariant))(rd + offsetof(RenderDevice, shader_variants), R<u64>(rd + offsetof(RenderDevice, context)), 2, key);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), 3, 0);
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(u64) * 14);
        W<u32>(R<u64>(e + offsetof(TileTargets, post)) + offsetof(PostTargets, history_index), R<u32>(R<u64>(e + offsetof(TileTargets, post)) + offsetof(PostTargets, history_index)) ^ 1);
        s20_resolve.fetch_add(1, std::memory_order_relaxed);
    } else {
        W<u64>(sp + offsetof(SceneStack, pass_value_g), lights);
    }
    c->rcx = view;
    c->r12 = e;
    c->r13 = rd;
    s20_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::TemporalResolveEnd);
}

u64 PS4_SYSV_ABI LateCallbacks(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->rcx, sp = c->rsp, e = c->r12;
    const u64 out = R<u64>(sp + offsetof(SceneStack, pass_value_g));
    if (R<u32>(out + offsetof(TargetSet, count)) >= 9 && R<u32>(view + offsetof(RenderView, custom_items.count)) != 0) {
        return 0; // the engine's assert path
    }
    const auto items = [&](u8 bit, u32 kind) {
        for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, custom_items.count)); ++i) {
            const u64 item = R<u64>(R<u64>(view + offsetof(RenderView, custom_items.data)) + 8ull * static_cast<s32>(i));
            if ((R<u8>(item + offsetof(CustomItem, stage_bits)) & bit) != 0) {
                // The view is the fourth argument, as in the engine's loop (see Transparents).
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, u64)>(Vcall(item, offsetof(CustomItemFunctions, draw)))(item, kind, e, view);
                (kind == 8 ? s21_bit3 : s21_bit4).fetch_add(1, std::memory_order_relaxed);
            }
        }
    };
    if (R<u32>(view + offsetof(RenderView, custom_items.count)) != 0) {
        SetTargetList(rd, out, R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)));
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
            W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
            W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
        SetBlend(rd, offsetof(RenderDevice, blend_states[14]));
        items(8, 8);
    }
    if (R<u32>(sp + offsetof(SceneStack, pass_value_d)) == 0) {
        const u64 previous = R<u64>(rd + offsetof(RenderDevice, scene_depth));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u32)>(Global(At::ForwardListWithTargets))(rd, e, out, R<u64>(previous + offsetof(DepthTarget, depth_view)), view,
                                                                                                  R<u64>(R<u64>(previous + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)), 1);
        s21_fullscreen.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ProOff))(rd);
    {
        const u32 not_bit2 = ((R<u32>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, flags)) >> 2) & 1) ^ 1;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64)>(Global(At::TransparentList))(rd, out, e, R<u64>(rd + offsetof(RenderDevice, scene_depth)), R<u64>(rd + offsetof(RenderDevice, scene_depth)), view,
                                                                                                            R<u32>(sp + offsetof(SceneStack, pass_value_f)), not_bit2, 0);
    }
    {
        bool any = false;
        for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, custom_items.count)) && !any; ++i) {
            any = (R<u8>(R<u64>(R<u64>(view + offsetof(RenderView, custom_items.data)) + 8ull * static_cast<s32>(i)) + offsetof(CustomItem, stage_bits)) & 0x10) != 0;
        }
        if (any) {
            reinterpret_cast<Call2>(Global(At::CopyLightingToSpareTarget))(rd, R<u64>(out + offsetof(TargetSet, textures)));
            SetTargetList(rd, out, R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)));
            SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[50]), R<u64>(rd + offsetof(RenderDevice, scene_copy_view)));
            W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[51]), R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view)));
            items(0x10, 0x10);
        }
    }
    {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
            W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
            W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetBlend(rd, offsetof(RenderDevice, blend_states));
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[1]), 0);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_buffers), R<u64>(rd + offsetof(RenderDevice, quad_vertex_buffer)));
        W<u32>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_strides), 0x10);
        W<u32>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_offsets), 0);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
        Topology(rd, 5);
    }
    if (R<u32>(R<u64>(sp + offsetof(SceneStack, frame)) + offsetof(FrameData, camera_cut)) != 0 || R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, paused)) != 0) {
        std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), 0, 0x10);
        const u64 velocity = R<u64>(R<u64>(rd + offsetof(RenderDevice, velocity_targets) + 8ull * R<u32>(rd + offsetof(RenderDevice, velocity_index))) + offsetof(RenderTexture, target_view));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::ClearRtv))(R<u64>(rd + offsetof(RenderDevice, context)), velocity, sp + offsetof(SceneStack, scratch_d[0]));
        s21_cuts.fetch_add(1, std::memory_order_relaxed);
    }
    c->r12 = e;
    c->r13 = rd;
    s21_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::ResolvePassEnd);
}

u64 PS4_SYSV_ABI BentNormals(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp, e = c->r12;
    const u64 a = R<u64>(e + offsetof(TileTargets, occlusion_history));
    const bool run = R<u32>(sp + offsetof(SceneStack, pass_value_e)) != 0 && R<u64>(rd + offsetof(RenderDevice, masked_light_count)) != 0;
    const auto resize = [&] {
        const u64 previous = R<u64>(rd + offsetof(RenderDevice, scene_depth));
        W<u32>(a + offsetof(OcclusionHistory, is_clean), 0);
        const u64 size = R<u64>(previous + offsetof(DepthTarget, width));
        const u64 t = R<u64>(a + offsetof(OcclusionHistory, targets));
        if (R<u32>(t + offsetof(TargetSet, width)) * 2 != static_cast<u32>(size) || R<u32>(t + offsetof(TargetSet, height)) * 2 != static_cast<u32>(size >> 32)) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::SetUpVolumeList))(a, static_cast<u32>(size) >> 1, static_cast<u32>(size >> 33));
            s22_resized.fetch_add(1, std::memory_order_relaxed);
        }
        return R<u64>(R<u64>(previous + offsetof(DepthTarget, texture)) + offsetof(RenderTexture, shader_view));
    };
    const auto history = [&] { return R<u64>(R<u64>(a + offsetof(OcclusionHistory, history) + 8ull * R<u32>(a + offsetof(OcclusionHistory, history_index))) + offsetof(RenderTexture, shader_view)); };
    if (!run) {
        if (R<u32>(a + offsetof(OcclusionHistory, is_clean)) == 0) {
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            W<u32>(a + offsetof(OcclusionHistory, is_clean), 1);
            std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), 0, 0x10);
            const u64 t = R<u64>(a + offsetof(OcclusionHistory, targets));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::ClearRtv))(ctx, R<u64>(t + offsetof(TargetSet, target_views)), sp + offsetof(SceneStack, scratch_d[0]));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::ClearRtv))(ctx, R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, target_views[1])), sp + offsetof(SceneStack, scratch_d[0]));
            reinterpret_cast<Call2>(Global(At::EliminateFastClear))(ctx, R<u64>(R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, texture)));
            reinterpret_cast<Call2>(Global(At::EliminateFastClear))(ctx, R<u64>(R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, textures[1])) + offsetof(RenderTexture, texture)));
            s22_cleared.fetch_add(1, std::memory_order_relaxed);
        }
    } else if ((R<u8>(R<u64>(sp + offsetof(SceneStack, settings)) + offsetof(EnvironmentSettings, occlusion_flags)) & 1) == 0) {
        const u64 depth_view = resize();
        const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
        const auto target = [&](u64 view) {
            W<u32>(g + offsetof(GraphicsContext, target_count), 1);
            W<u64>(g + offsetof(GraphicsContext, target_views), view);
            std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
            W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
            W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
        };
        {
            const u64 t = R<u64>(a + offsetof(OcclusionHistory, targets));
            Viewport(rd, R<u32>(t + offsetof(TargetSet, width)), R<u32>(t + offsetof(TargetSet, height)));
        }
        W<u64>(g + offsetof(GraphicsContext, vertex_constant_buffers[0xc]), R<u64>(a + offsetof(OcclusionHistory, constant_buffer)));
        W<u64>(g + offsetof(GraphicsContext, pixel_constant_buffers[0xc]), R<u64>(a + offsetof(OcclusionHistory, constant_buffer)));
        target(R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, target_views)));
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views), 0);
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[1]), depth_view);
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[2]), 0);
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[3]), history());
        SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[50].shader)), 1);
        SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[37].shader)), 2);
        W<u64>(g + offsetof(GraphicsContext, vertex_layout), 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(g, 3, 0);
        target(R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, target_views[1])));
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views), R<u64>(R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)));
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[1]), depth_view);
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[2]), 0);
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[3]), history());
        SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[50].shader)), 1);
        SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[38].shader)), 2);
        W<u64>(g + offsetof(GraphicsContext, vertex_layout), 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(g, 3, 0);
        {
            const u64 out = R<u64>(sp + offsetof(SceneStack, pass_value_g));
            Viewport(rd, R<u32>(out + offsetof(TargetSet, width)), R<u32>(out + offsetof(TargetSet, height)));
        }
        s22_pixel.fetch_add(1, std::memory_order_relaxed);
    } else {
        const u64 x = R<u64>(sp + offsetof(SceneStack, async_context));
        {
            const u64 buffers[10] = {R<u64>(rd + offsetof(RenderDevice, frame_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, object_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)), 0, R<u64>(rd + offsetof(RenderDevice, light_mask_buffer)), R<u64>(rd + offsetof(RenderDevice, cascade_constant_buffer)),
                                     R<u64>(rd + offsetof(RenderDevice, scene_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, sky_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, screen_constant_buffer)), R<u64>(rd + offsetof(RenderDevice, decal_constant_buffer))};
            std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_a[0])), buffers, sizeof(buffers));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(x, offsetof(ContextFunctions, set_constant_buffers)))(x, 0, 10, sp + offsetof(SceneStack, scratch_a[0]));
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(x, offsetof(ContextFunctions, set_compute_limit)))(x, 0x36, 0, 0);
        const u64 holder = R<u64>(R<u64>(e + offsetof(TileTargets, tile_buffers)) + offsetof(TileBuffers, tile_word_view));
        W<u64>(sp + offsetof(SceneStack, pass_value_f), holder);
        const u64 depth_view = resize();
        const u64 t = R<u64>(a + offsetof(OcclusionHistory, targets));
        const u32 gx = (R<u32>(t + offsetof(TargetSet, width)) + 7) >> 3, gy = (R<u32>(t + offsetof(TargetSet, height)) + 7) >> 3;
        W<u64>(sp + offsetof(SceneStack, scratch_a[0]), R<u64>(a + offsetof(OcclusionHistory, constant_buffer)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(x, offsetof(ContextFunctions, set_constant_buffers)))(x, 0xc, 1, sp + offsetof(SceneStack, scratch_a[0]));
        const auto uav = [&](u64 slot, u64 value) {
            W<u64>(slot, value);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Vcall(x, offsetof(ContextFunctions, set_write_views)))(x, 0, 1, slot, 0);
        };
        const auto srvs = [&](u64 first, u64 third) {
            W<u64>(sp + offsetof(SceneStack, scratch_d[0]), first);
            W<u64>(sp + offsetof(SceneStack, scratch_d[2]), depth_view);
            W<u64>(sp + offsetof(SceneStack, scratch_d[4]), third);
            W<u64>(sp + offsetof(SceneStack, scratch_d[6]), history());
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Vcall(x, offsetof(ContextFunctions, set_shader_views)))(x, 0, 4, sp + offsetof(SceneStack, scratch_d[0]));
        };
        const auto dispatch = [&](u64 shader) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(x, offsetof(ContextFunctions, set_compute_shader)))(x, shader, 0, 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(x, offsetof(ContextFunctions, dispatch_with_fence)))(x, gx, gy, 1);
        };
        uav(sp + offsetof(SceneStack, scratch_c[0]), R<u64>(R<u64>(t + offsetof(TargetSet, textures)) + offsetof(RenderTexture, write_view)));
        srvs(0, 0);
        dispatch(R<u64>(rd + offsetof(RenderDevice, compute_shaders[20].shader)));
        uav(sp + offsetof(SceneStack, scratch_c[0]), 0);
        uav(sp + offsetof(SceneStack, scratch_b[0]), R<u64>(R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, textures[1])) + offsetof(RenderTexture, write_view)));
        srvs(R<u64>(R<u64>(R<u64>(a + offsetof(OcclusionHistory, targets)) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)), holder);
        dispatch(R<u64>(rd + offsetof(RenderDevice, compute_shaders[21].shader)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(x, offsetof(ContextFunctions, after_last_dispatch)))(x);
        s22_compute.fetch_add(1, std::memory_order_relaxed);
    }
    c->r12 = e;
    c->r13 = rd;
    s22_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::BentNormalsEnd);
}

u64 PS4_SYSV_ABI PostFilters(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp, e = c->r12;
    const u64 e3 = R<u64>(e + offsetof(TileTargets, target_sets[3]));
    if (R<u32>(e3 + offsetof(TargetSet, count)) >= 9) {
        return 0; // the engine's assert path
    }
    W<u64>(rd + offsetof(RenderDevice, lit_export_view), R<u64>(R<u64>(R<u64>(sp + offsetof(SceneStack, pass_value_g)) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)));
    if (R<u32>(sp + offsetof(SceneStack, no_async_filter)) != 0 && R<u32>(sp + offsetof(SceneStack, debug_picture)) == 0) {
        UnbindTargets(rd, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(At::PostFilterDriver))(sp + offsetof(SceneStack, scratch_d[0]), rd, R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(sp + offsetof(SceneStack, view)), 0,
                                                                                                    R<u32>(sp + offsetof(SceneStack, no_async_filter)));
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(GraphicsContext::pixel_shader_views));
        s23_filters.fetch_add(1, std::memory_order_relaxed);
    }
    {
        const u32 display = R<u32>(Global(At::DisplayWidth));
        const float w = static_cast<float>(static_cast<s32>(display & 0xffff)), h = static_cast<float>(static_cast<s32>(display >> 16));
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<float>(sp + offsetof(SceneStack, pass_value_b), w);
        W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].x), 0);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].y), 0);
        W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), w);
        W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), h);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
        W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
        W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
        W<float>(sp + offsetof(SceneStack, pass_value_a), h);
    }
    SetTargetList(rd, e3, R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)));
    Viewport(rd, R<u32>(e3 + offsetof(TargetSet, width)), R<u32>(e3 + offsetof(TargetSet, height)));
    c->r13 = rd;
    s23_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::PostFiltersEnd);
}

namespace {
void Smaa(u64 rd, u64 sp, u64 e, u64 target, u64 source) {
    const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
    const u64 s = R<u64>(e + offsetof(TileTargets, post));
    const u64 settings = R<u64>(sp + offsetof(SceneStack, settings));
    const u64 current = R<u64>(rd + offsetof(RenderDevice, depth_copy));
    const u64 e4 = R<u64>(e + offsetof(TileTargets, target_sets[4]));
    const u64 weights_view = R<u64>(R<u64>(e4 + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)), weights_target = R<u64>(e4 + offsetof(TargetSet, target_views));
    const u64 frame = R<u64>(rd + offsetof(RenderDevice, frame_counter)), depth = R<u64>(current + offsetof(DepthTarget, target_view));
    const u64 velocity = R<u64>(R<u64>(rd + offsetof(RenderDevice, velocity_targets) + 8ull * R<u32>(rd + offsetof(RenderDevice, velocity_index))) + offsetof(RenderTexture, shader_view));
    const s32 index = R<s32>(s + offsetof(PostTargets, edge_target_index));
    const s32 k = 1 - index;
    const s64 q = R<s32>(settings + offsetof(EnvironmentSettings, smoothing_quality));
    const u32 kind = R<u32>(settings + offsetof(EnvironmentSettings, antialiasing_kind));
    const u64 previous_counter = R<u64>(s + offsetof(PostTargets, last_frame));
    W<u64>(sp + offsetof(SceneStack, projector_count), weights_view);
    W<u64>(sp + offsetof(SceneStack, shared_input_view), weights_target);
    W<u64>(sp + offsetof(SceneStack, pass_view), previous_counter);
    W<s64>(sp + offsetof(SceneStack, pass_value_e), q);
    W<u32>(sp + offsetof(SceneStack, pass_value_f), kind);
    std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, scratch_d[0])), 0, 0x10);
    if (R<u64>(g + offsetof(GraphicsContext, pixel_samplers[10])) != R<u64>(rd + offsetof(RenderDevice, bloom_sampler))) {
        W<u64>(g + offsetof(GraphicsContext, pixel_samplers[10]), R<u64>(rd + offsetof(RenderDevice, bloom_sampler)));
        W<u8>(g + offsetof(GraphicsContext, changed_samplers), R<u8>(g + offsetof(GraphicsContext, changed_samplers)) | 4);
    }
    if (R<u64>(g + offsetof(GraphicsContext, pixel_samplers[11])) != R<u64>(rd + offsetof(RenderDevice, fog_sampler))) {
        W<u64>(g + offsetof(GraphicsContext, pixel_samplers[11]), R<u64>(rd + offsetof(RenderDevice, fog_sampler)));
        W<u8>(g + offsetof(GraphicsContext, changed_samplers), R<u8>(g + offsetof(GraphicsContext, changed_samplers)) | 8);
    }
    W<u64>(sp + offsetof(SceneStack, input_view_b), source);
    W<u64>(sp + offsetof(SceneStack, light_buffer_view), velocity);
    W<u64>(sp + offsetof(SceneStack, scene_depth_view), target);
    W<u64>(sp + offsetof(SceneStack, second_target_view), frame);
    W<u64>(sp + offsetof(SceneStack, input_view_a), depth);
    W<u64>(sp + offsetof(SceneStack, pass_value_g), g + offsetof(GraphicsContext, target_views[1]));
    W<s64>(sp + offsetof(SceneStack, pass_index), index);
    W<s64>(sp + offsetof(SceneStack, pass_value_c), k);
    const auto edges = [&](s32 n) { return R<u64>(s + offsetof(PostTargets, edge_targets) + 8ll * n); };
    using ClearFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
    reinterpret_cast<ClearFn>(Global(At::ClearRtv))(g, R<u64>(edges(k) + offsetof(RenderTexture, target_view)), sp + offsetof(SceneStack, scratch_d[0]));
    reinterpret_cast<ClearFn>(Global(At::ClearRtv))(g, weights_target, sp + offsetof(SceneStack, scratch_d[0]));
    std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_count)), 0, sizeof(u32) + sizeof(GraphicsContext::target_views));
    W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
    W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
    W<u64>(g + offsetof(GraphicsContext, vertex_layout), 0);
    W<u64>(g + offsetof(GraphicsContext, index_buffer), 0);
    W<u64>(g + offsetof(GraphicsContext, index_format), 0x39);
    W<u64>(g + offsetof(GraphicsContext, blend_state), R<u64>(s + offsetof(PostTargets, edge_blend_state)));
    std::memcpy(reinterpret_cast<void*>(g + offsetof(GraphicsContext, blend_factors)), reinterpret_cast<const void*>(Global(At::ShadowBlendFactors)), 0x10);
    W<u32>(g + offsetof(GraphicsContext, sample_mask), 0xffffffffu);
    W<u8>(g + offsetof(GraphicsContext, blend_changed), 1);
    const auto viewport = [&] {
        const u64 size = R<u64>(s + offsetof(PostTargets, edge_width));
        Viewport(rd, static_cast<u32>(size), static_cast<u32>(size >> 32));
    };
    viewport();
    const u64 cb = R<u64>(s + offsetof(PostTargets, edge_constant_buffer));
    if (kind == 3) {
        const bool bit = (R<u32>(sp + offsetof(SceneStack, pass_value_d)) & 2) != 0;
        const bool flag = bit ? (k != 0) : (k == 0);
        std::memcpy(reinterpret_cast<void*>(s + offsetof(PostTargets, edge_constants)), reinterpret_cast<const void*>(Global(flag ? At::SmaaNumbersFlagged : At::SmaaNumbersPlain)), 0x10);
    } else {
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, edge_constants)), 0, 0x10);
    }
    {
        const u64 size = R<u64>(s + offsetof(PostTargets, edge_width));
        const float w = static_cast<float>(static_cast<u32>(size)), h = static_cast<float>(static_cast<u32>(size >> 32));
        const float one = R<float>(Global(At::ShadowClearDepth));
        W<float>(s + offsetof(PostTargets, inverse_width), one / w);
        W<float>(s + offsetof(PostTargets, inverse_height), one / h);
        W<float>(s + offsetof(PostTargets, edge_target_width), w);
        W<float>(s + offsetof(PostTargets, edge_target_height), h);
    }
    UpdateBuffer(g, cb, s + offsetof(PostTargets, edge_constants));
    W<u64>(g + offsetof(GraphicsContext, pixel_constant_buffers[2]), cb);
    W<u64>(g + offsetof(GraphicsContext, vertex_constant_buffers[2]), cb);
    const auto bind = [&](u64 view) {
        W<u32>(g + offsetof(GraphicsContext, target_count), 1);
        W<u64>(g + offsetof(GraphicsContext, target_views), view);
        std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
        W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
        W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
    };
    const auto table = [&](u64 base) { return R<u32>(Global(base) + 4ull * q); };
    const auto draw = [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(g, 3, 0); };
    // edges
    bind(R<u64>(edges(k) + offsetof(RenderTexture, target_view)));
    SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[73].shader)), 1);
    SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders) + sizeof(ShaderSlot) * table(At::SmaaFirstShaders)), 2);
    W<u64>(g + offsetof(GraphicsContext, pixel_shader_views), source);
    draw();
    // blend weights
    bind(weights_target);
    SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders) + sizeof(ShaderSlot) * table(At::SmaaSecondShaders)), 1);
    SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders) + sizeof(ShaderSlot) * table(At::SmaaThirdShaders)), 2);
    W<u64>(g + offsetof(GraphicsContext, pixel_shader_views), R<u64>(edges(k) + offsetof(RenderTexture, shader_view)));
    std::memcpy(reinterpret_cast<void*>(g + offsetof(GraphicsContext, pixel_shader_views[1])), reinterpret_cast<const void*>(s + offsetof(PostTargets, area_lookup_view)), 0x10);
    draw();
    // neighbourhood blend
    if (kind == 3) {
        bind(R<u64>(edges(k) + offsetof(RenderTexture, target_view)));
        SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[74].shader)), 1);
        SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[109].shader)), 2);
        W<u64>(s + offsetof(PostTargets, last_frame), frame);
    } else {
        bind(target);
        viewport();
        SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[74].shader)), 1);
        SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[102].shader)), 2);
    }
    W<u64>(g + offsetof(GraphicsContext, pixel_shader_views), source);
    W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[1]), weights_view);
    W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[2]), velocity);
    W<u64>(g + offsetof(GraphicsContext, depth_stencil_state), R<u64>(s + offsetof(PostTargets, depth_stencil_states[0])));
    W<u32>(g + offsetof(GraphicsContext, stencil_reference), 0);
    W<u8>(g + offsetof(GraphicsContext, depth_stencil_changed), 1);
    draw();
    if (kind == 3) {
        bind(target);
        viewport();
        SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[74].shader)), 1);
        SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[110].shader)), 2);
        const u64 now = R<u64>(edges(k) + offsetof(RenderTexture, shader_view));
        const u64 before = previous_counter + 1 == frame ? R<u64>(edges(index) + offsetof(RenderTexture, shader_view)) : now;
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views), now);
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[1]), before);
        W<u64>(g + offsetof(GraphicsContext, pixel_shader_views[2]), velocity);
        W<u64>(g + offsetof(GraphicsContext, depth_stencil_state), R<u64>(s + offsetof(PostTargets, depth_stencil_states[0])));
        W<u32>(g + offsetof(GraphicsContext, stencil_reference), 0);
        W<u8>(g + offsetof(GraphicsContext, depth_stencil_changed), 1);
        draw();
        s24_temporal.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(g + offsetof(GraphicsContext, target_count), 1);
    W<u64>(g + offsetof(GraphicsContext, target_views), target);
    std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
    W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(g + offsetof(GraphicsContext, depth_view), depth);
    W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
    std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(u64) * 3);
    W<s32>(s + offsetof(PostTargets, edge_target_index), 1 - R<s32>(s + offsetof(PostTargets, edge_target_index)));
    W<u64>(g + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
    W<u64>(g + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
}
} // namespace

u64 PS4_SYSV_ABI FinalAa(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp;
    const u32 mode = R<u32>(sp + offsetof(SceneStack, forced_mode));
    s24_modes[mode < 5 ? mode : 5].fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
        s24_pro.fetch_add(1, std::memory_order_relaxed);
        return 0; // the Pro checkerboard resolve stays with the engine
    }
    W<u32>(sp + offsetof(SceneStack, pass_value_d), R<u32>(R<u64>(sp + offsetof(SceneStack, settings)) + offsetof(EnvironmentSettings, change_flags)));
    const u64 e = R<u64>(sp + offsetof(SceneStack, tile_targets));
    const u64 view = R<u64>(sp + offsetof(SceneStack, view));
    u64 slot;
    if ((R<u8>(e + offsetof(TileTargets, setup_flags[1])) & 1) != 0 && R<u32>(sp + offsetof(SceneStack, debug_picture)) == 0) {
        slot = R<u64>(e + offsetof(TileTargets, post)) + offsetof(PostTargets, post_targets[3].target_view);
    } else {
        const u32 index = R<u32>(view + offsetof(RenderView, paused_index));
        slot = R<u64>(e + offsetof(TileTargets, target_sets[3])) + offsetof(TargetSet, target_views) + 8ull * (index != 0xffffffffu ? index : 0);
    }
    const u64 target = R<u64>(slot);
    const u64 source = mode == 4 ? R<u64>(R<u64>(R<u64>(sp + offsetof(SceneStack, pass_value_g)) + offsetof(TargetSet, textures)) + offsetof(RenderTexture, shader_view)) : R<u64>(R<u64>(e + offsetof(TileTargets, post)) + offsetof(PostTargets, post_targets[2].shader_view));
    {
        const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(g + offsetof(GraphicsContext, target_count), 1);
        W<u64>(g + offsetof(GraphicsContext, target_views), target);
        std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
        W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
        W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
        W<u64>(g + offsetof(GraphicsContext, vertex_layout), 0);
    }
    if (mode == 2 || mode == 3) {
        Smaa(rd, sp, e, target, source);
        s24_smaa.fetch_add(1, std::memory_order_relaxed);
    } else if (mode <= 4) {
        const u32 shader = mode == 0 ? 0x50 : (mode == 1 ? 0x5f : 0x4e);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, u64, u64, u64)>(Global(At::FullScreenPass))(rd, shader, source, 0, 0, 0);
    }
    c->r10 = view;
    c->r12 = e;
    c->r13 = rd;
    s24_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::FinalAaEnd);
}

u64 PS4_SYSV_ABI FinalCopy(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp, e = c->r12, view = c->r10;
    const u64 settings = R<u64>(sp + offsetof(SceneStack, settings));
    if ((R<u8>(settings + offsetof(EnvironmentSettings, occlusion_flags)) & 1) != 0) {
        const u64 x = R<u64>(sp + offsetof(SceneStack, async_context));
        LabelWait(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(x, offsetof(ContextFunctions, signal_label)))(x));
        s25_waits.fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u8>(rd + offsetof(RenderDevice, hdr_output)) != 0 || R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
        s25_engine.fetch_add(1, std::memory_order_relaxed);
        return Global(At::FinalCopyWait); // HDR output / Pro checkerboard: the engine continues after its wait
    }
    W<u64>(sp + offsetof(SceneStack, scene_depth_view), 0);
    W<u32>(sp + offsetof(SceneStack, pass_value_c), 0);
    if (R<u32>(sp + offsetof(SceneStack, debug_picture)) == 0 && R<u32>(sp + offsetof(SceneStack, forced_mode)) != 4) {
        const u64 s = R<u64>(e + offsetof(TileTargets, post));
        const u64 saved_export = R<u64>(rd + offsetof(RenderDevice, lit_export_view));
        W<u64>(sp + offsetof(SceneStack, pass_value_f), saved_export);
        const u64 saved_1510 = R<u64>(s + offsetof(PostTargets, post_targets[2].shader_view)), saved_1518 = R<u64>(s + offsetof(PostTargets, post_targets[2].write_view));
        W<u64>(sp + offsetof(SceneStack, pass_value_g), saved_1510);
        if ((R<u8>(e + offsetof(TileTargets, setup_flags[1])) & 1) != 0) {
            W<u64>(rd + offsetof(RenderDevice, lit_export_view), R<u64>(s + offsetof(PostTargets, post_targets[3].shader_view)));
        } else {
            const u32 index = R<u32>(view + offsetof(RenderView, paused_index));
            W<u64>(rd + offsetof(RenderDevice, lit_export_view), R<u64>(R<u64>(R<u64>(e + offsetof(TileTargets, target_sets[3])) + offsetof(TargetSet, textures) + 8ull * (index != 0xffffffffu ? index : 0)) + offsetof(RenderTexture, shader_view)));
        }
        UnbindTargets(rd, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(At::PostFilterDriver))(sp + offsetof(SceneStack, scratch_d[0]), rd, R<u64>(rd + offsetof(RenderDevice, context)), view, 3, R<u32>(sp + offsetof(SceneStack, no_async_filter)));
        const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u32>(rd + offsetof(RenderDevice, scene_in_back_buffer)) != 0) {
            W<u32>(sp + offsetof(SceneStack, pass_value_c), 1);
            W<u32>(g + offsetof(GraphicsContext, target_count), 4);
            W<u64>(g + offsetof(GraphicsContext, target_views), R<u64>(rd + offsetof(RenderDevice, back_buffer_view)));
            std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
            W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
            W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
            W<u32>(g + offsetof(GraphicsContext, viewport_count), 1);
            W<u32>(g + offsetof(GraphicsContext, viewports[0].x), 0);
            W<u32>(g + offsetof(GraphicsContext, viewports[0].y), 0);
            W<float>(g + offsetof(GraphicsContext, viewports[0].width), R<float>(sp + offsetof(SceneStack, pass_value_b)));
            W<float>(g + offsetof(GraphicsContext, viewports[0].height), R<float>(sp + offsetof(SceneStack, pass_value_a)));
            W<u32>(g + offsetof(GraphicsContext, viewports[0].min_depth), 0);
            W<u32>(g + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
            W<u8>(g + offsetof(GraphicsContext, viewports_changed), 1);
        } else {
            W<u64>(sp + offsetof(SceneStack, pass_value_e), saved_1518);
            const u64 e3 = R<u64>(e + offsetof(TileTargets, target_sets[3]));
            const u64 depth = R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view));
            const u32 index = R<u32>(view + offsetof(RenderView, paused_index));
            if (index != 0xffffffffu) {
                W<u32>(g + offsetof(GraphicsContext, target_count), 1);
                W<u64>(g + offsetof(GraphicsContext, target_views), R<u64>(e3 + offsetof(TargetSet, target_views) + 8ull * index));
                std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
                W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
                W<u64>(g + offsetof(GraphicsContext, depth_view), depth);
                W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
            } else {
                W<u64>(sp + offsetof(SceneStack, pass_value_d), depth);
                SetTargetList(rd, e3, depth); // over 8 targets the engine asserts
            }
            W<u32>(sp + offsetof(SceneStack, pass_value_c), 0);
            Viewport(rd, R<u32>(e3 + offsetof(TargetSet, width)), R<u32>(e3 + offsetof(TargetSet, height)));
        }
        {
            const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, copy_matrix[0])), identity, sizeof(identity));
            std::memset(reinterpret_cast<void*>(sp + offsetof(SceneStack, copy_offset[0])), 0, 0x10);
            W<u64>(sp + offsetof(SceneStack, scene_depth_view), 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(At::CopyToDisplayTarget))(rd, R<u64>(s + offsetof(PostTargets, post_targets[2].shader_view)), sp + offsetof(SceneStack, copy_matrix[0]), sp + offsetof(SceneStack, copy_offset[0]), 0);
        }
        W<u64>(rd + offsetof(RenderDevice, lit_export_view), saved_export);
        W<u64>(R<u64>(e + offsetof(TileTargets, post)) + offsetof(PostTargets, post_targets[2].shader_view), saved_1510);
        W<u64>(R<u64>(e + offsetof(TileTargets, post)) + offsetof(PostTargets, post_targets[2].write_view), saved_1518);
        s25_post.fetch_add(1, std::memory_order_relaxed);
    }
    s25_frames.fetch_add(1, std::memory_order_relaxed);
    const u32 debug_view = R<u32>(R<u64>(sp + offsetof(SceneStack, environment)) + offsetof(ViewEnvironment, debug_view));
    if (debug_view - 1 <= 0x16) {
        s25_debug.fetch_add(1, std::memory_order_relaxed);
        c->r10 = view;
        c->r12 = e;
        c->r13 = rd;
        return Global(At::DebugViewSwitch); // the debug view switch stays with the engine
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32, float)>(Global(At::ViewConstants))(R<u64>(sp + offsetof(SceneStack, frame_constants)), R<u64>(rd + offsetof(RenderDevice, context)), view, 1, 0.0f);
    W<u32>(rd + offsetof(RenderDevice, debug_view), debug_view);
    c->r12 = e;
    c->r13 = rd;
    return Global(At::FinalCopyEnd);
}

u64 PS4_SYSV_ABI OverlayItems(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, sp = c->rsp, e = c->r12;
    const u64 view = R<u64>(sp + offsetof(SceneStack, view));
    s26_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(view + offsetof(RenderView, overlay_items.count)) == 0 && R<u32>(view + offsetof(RenderView, flagged_batches[0].count)) == 0 && R<u32>(view + offsetof(RenderView, flagged_batches[1].count)) == 0) {
        c->r10 = view;
        c->r12 = e;
        c->r13 = rd;
        return Global(At::OverlayItemsEnd);
    }
    {
        const u64 size = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, display_width));
        const u32 sign = R<u32>(Global(At::OverlaySignMask));
        const auto neg = [&](float v) {
            u32 bits;
            std::memcpy(&bits, &v, 4);
            bits ^= sign;
            float out;
            std::memcpy(&out, &bits, 4);
            return out;
        };
        const float w = static_cast<float>(static_cast<u32>(size)), h = static_cast<float>(static_cast<u32>(size >> 32));
        const float one = R<float>(Global(At::ShadowClearDepth));
        const float sx = one / w;
        const float sy = one / neg(h);
        W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[0]), sx + sx);
        std::memset(reinterpret_cast<void*>(rd + offsetof(RenderDevice, screen_to_clip.rows[0].y)), 0, 0x10);
        W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[1].y), sy + sy);
        std::memset(reinterpret_cast<void*>(rd + offsetof(RenderDevice, screen_to_clip.rows[1].z)), 0, 0x10);
        W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[2].z), 0xbf800000u);
        W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[2].w), 0);
        W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[3]), neg(w * sx));
        W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[3].y), neg(h * sy));
        W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[3].z), 0x80000000u);
        W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[3].w), 0x3f800000u);
        UpdateBuffer(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, screen_constant_buffer)), rd + offsetof(RenderDevice, screen_to_clip));
    }
    using SlotPass = void(PS4_SYSV_ABI*)(u64, u64, u32);
    if (R<u32>(view + offsetof(RenderView, flagged_batches[0].count)) != 0) {
        reinterpret_cast<SlotPass>(Global(At::DrawPassSlot))(rd, view, 0x11);
    }
    if (R<u32>(view + offsetof(RenderView, overlay_items.count)) != 0) {
        const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u64>(g + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
            W<u64>(g + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
            W<u8>(g + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetBlend(rd, offsetof(RenderDevice, blend_states[1]));
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[1]), 0);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[1])));
        Topology(rd, 4);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, overlay_constant_buffer)));
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, overlay_constant_buffer)));
        u32 blend_kind = 0;
        u64 previous_mesh = 0;
        W<u32>(sp + offsetof(SceneStack, pass_value_f), 0);
        W<u64>(sp + offsetof(SceneStack, pass_value_e), rd + offsetof(RenderDevice, overlay_constants));
        W<u64>(sp + offsetof(SceneStack, pass_value_d), rd + offsetof(RenderDevice, overlay_constants[1]));
        W<u64>(sp + offsetof(SceneStack, pass_value_g), 0);
        for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, overlay_items.count)); ++i) {
            const u64 item = R<u64>(R<u64>(view + offsetof(RenderView, overlay_items.data)) + 8ull * static_cast<s32>(i));
            const u64 mesh = R<u64>(item + offsetof(OverlayItem, mesh));
            const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
            if (mesh != previous_mesh) {
                if (mesh == 0) {
                    continue;
                }
                u64 holder = R<u64>(mesh + offsetof(MeshBuffer, holder));
                if (holder == 0) {
                    holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(MeshBufferHolder));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::LightBufferConstruct))(holder);
                    W<u64>(holder, Global(At::BufferHolderFunctions));
                    W<u64>(holder + offsetof(MeshBufferHolder, buffers), 0);
                    reinterpret_cast<Call2>(Global(At::SetBufferHolder))(holder, mesh);
                    W<u64>(mesh + offsetof(MeshBuffer, holder), holder);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::MakeBufferHolder))(holder, R<u64>(rd + offsetof(RenderDevice, context)), mesh, 0);
                    s26_holders.fetch_add(1, std::memory_order_relaxed);
                }
                const u64 buffers = R<u64>(holder + offsetof(MeshBufferHolder, buffers));
                const u64 vertices = R<u64>(R<u64>(buffers + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
                const u64 index_object = R<u64>(buffers + offsetof(GpuBuffers, index_object));
                const u64 indices = index_object != 0 ? R<u64>(index_object + offsetof(GpuBufferObject, buffer)) : 0;
                const u64 g2 = R<u64>(rd + offsetof(RenderDevice, context));
                W<u64>(g2 + offsetof(GraphicsContext, vertex_buffers), R<u64>(vertices + offsetof(GpuBuffer, buffer)));
                W<u32>(g2 + offsetof(GraphicsContext, vertex_strides), R<u32>(vertices + offsetof(GpuBuffer, stride)));
                W<u32>(g2 + offsetof(GraphicsContext, vertex_offsets), 0);
                W<u64>(g2 + offsetof(GraphicsContext, index_buffer), indices != 0 ? R<u64>(indices + offsetof(GpuBuffer, buffer)) : 0);
                W<u64>(g2 + offsetof(GraphicsContext, index_format), 0x39);
                const u64 texture = R<u64>(R<u64>(holder + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, other_object));
                if (texture != 0 && R<u64>(texture + offsetof(GpuBufferObject, buffer)) != 0) {
                    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_shader_views), R<u64>(R<u64>(texture + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view)));
                }
                previous_mesh = R<u64>(item + offsetof(OverlayItem, mesh));
                W<u64>(sp + offsetof(SceneStack, pass_value_g), previous_mesh);
            }
            (void)ctx;
            const u32 kind = R<u32>(item + offsetof(OverlayItem, blend_kind));
            if (blend_kind != kind) {
                if (kind == 2) {
                    SetBlend(rd, offsetof(RenderDevice, blend_states[4]));
                } else if (kind == 1) {
                    SetBlend(rd, offsetof(RenderDevice, blend_states[3]));
                } else if (kind == 0) {
                    SetBlend(rd, offsetof(RenderDevice, blend_states[1]));
                }
                blend_kind = kind;
                W<u32>(sp + offsetof(SceneStack, pass_value_f), kind);
            }
            {
                const u64 a = GpuView(rd, R<u64>(item + offsetof(OverlayItem, texture)));
                const u64 b = GpuView(rd, R<u64>(item + offsetof(OverlayItem, texture)));
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views), a);
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[1]), b);
            }
            if (!t_defer_consume) {
                ReleaseRef32(R<u64>(item + offsetof(OverlayItem, texture)));
                ReleaseRef32(R<u64>(item + offsetof(OverlayItem, other_texture)));
            } else {
                c_deferred_releases.fetch_add(2, std::memory_order_relaxed);
                Collect(R<u64>(item + offsetof(OverlayItem, texture)));
                Collect(R<u64>(item + offsetof(OverlayItem, other_texture)));
            }
            const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
            if (R<u32>(item + offsetof(OverlayItem, shader_id)) == 0) {
                SetShader(g, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[2].shader)), 1);
                SetShader(g, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[4].shader)), 2);
            } else {
                std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, overlay_constants)), reinterpret_cast<const void*>(item), sizeof(RenderDevice::overlay_constants));
                UpdateBuffer(g, R<u64>(rd + offsetof(RenderDevice, overlay_constant_buffer)), rd + offsetof(RenderDevice, overlay_constants));
                if (R<u8>(Global(At::SpellBackgroundNameReady)) == 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(At::GuardAcquire))(Global(At::SpellBackgroundNameReady)) != 0) {
                    const u32 hash = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64)>(Global(At::NameHash))(Global(At::TextSpellBackground));
                    const u32 id = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(At::NameId))(Global(At::TextSpellBackground), hash, 0xf, 0);
                    W<u32>(Global(At::SpellBackgroundName), id);
                    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::RegisterAtExit))(Global(At::DestroyNameText), Global(At::SpellBackgroundName), Global(At::ProgramHandle));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::GuardRelease))(Global(At::SpellBackgroundNameReady));
                }
                const u64 g3 = R<u64>(rd + offsetof(RenderDevice, context));
                if (R<u32>(item + offsetof(OverlayItem, shader_id)) == R<u32>(Global(At::SpellBackgroundName))) {
                    SetShader(g3, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[78].shader)), 1);
                    SetShader(g3, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[111].shader)), 2);
                } else {
                    SetShader(g3, offsetof(GraphicsContext, vertex_shader), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[2].shader)), 1);
                    SetShader(g3, offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[4].shader)), 2);
                }
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), R<u32>(item + offsetof(OverlayItem, triangle_count)) * 3, R<u32>(item + offsetof(OverlayItem, first_vertex)));
            s26_items.fetch_add(1, std::memory_order_relaxed);
        }
        std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_shader_views)), 0, 0x10);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
    }
    if (R<u32>(view + offsetof(RenderView, flagged_batches[1].count)) != 0) {
        reinterpret_cast<SlotPass>(Global(At::DrawPassSlot))(rd, view, 0x12);
    }
    c->r10 = view;
    c->r12 = R<u64>(sp + offsetof(SceneStack, tile_targets));
    c->r13 = rd;
    return Global(At::OverlayItemsEnd);
}

u64 PS4_SYSV_ABI OverlayLists(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->r10, e = c->r12;
    struct List {
        u32 count;
        u32 depth_stencil, blend, layout, vs, kind, flag;
    };
    const List lists[3] = {{offsetof(RenderView, flagged_batches[2].count), offsetof(RenderDevice, rasterizer_states[3]), offsetof(RenderDevice, blend_states[0]), offsetof(RenderDevice, vertex_layouts[3]), offsetof(RenderDevice, vertex_shaders[36].shader), 0x13, 1}, {offsetof(RenderView, draw_lists[DrawList::world_overlay].count), offsetof(RenderDevice, rasterizer_states[0]), offsetof(RenderDevice, blend_states[1]), offsetof(RenderDevice, vertex_layouts[3]), offsetof(RenderDevice, vertex_shaders[35].shader), 0xe, 1}, {offsetof(RenderView, draw_lists[DrawList::other_world_overlay].count), offsetof(RenderDevice, rasterizer_states[0]), offsetof(RenderDevice, blend_states[1]), offsetof(RenderDevice, vertex_layouts[2]), offsetof(RenderDevice, vertex_shaders[37].shader), 0xf, 0}};
    for (const List& list : lists) {
        if (R<u32>(view + list.count) == 0) {
            continue;
        }
        const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u64>(g + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + list.depth_stencil)) {
            W<u64>(g + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + list.depth_stencil));
            W<u8>(g + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetBlend(rd, list.blend);
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[6]), 0);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + list.layout));
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, vertex_shader), R<u64>(rd + list.vs), 1);
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[16].shader)), 2);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u32)>(Global(At::DrawPassList))(rd, view, list.kind, list.flag);
        s27_lists.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a6b_s27_overlay_list", "S27 in-world overlay list + {:#x}: {} entries", list.count, R<u32>(view + list.count));
    }
    c->r10 = view;
    c->r12 = e;
    c->r13 = rd;
    s27_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(view + offsetof(RenderView, items.count)) != 0 && (R<u8>(rd + offsetof(RenderDevice, debug_switches)) & 0x20) != 0) {
        s27_spheres.fetch_add(1, std::memory_order_relaxed);
        return Global(At::ProbeDebugSpheres); // the probe debug spheres stay with the engine
    }
    return Global(At::OverlayListsEnd);
}

namespace {
/// The screen-to-clip constants (2 / w, -2 / h, -1, 1 from engine core + 0x1d8) into render device + 0x34c0 and the CB + 0x3500.
void ScreenToClip(u64 rd) {
    const u64 size = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, display_width));
    const u32 sign = R<u32>(Global(At::OverlaySignMask));
    const auto neg = [&](float v) {
        u32 bits;
        std::memcpy(&bits, &v, 4);
        bits ^= sign;
        float out;
        std::memcpy(&out, &bits, 4);
        return out;
    };
    const float w = static_cast<float>(static_cast<u32>(size)), h = static_cast<float>(static_cast<u32>(size >> 32));
    const float one = R<float>(Global(At::ShadowClearDepth));
    const float sx = one / w;
    const float sy = one / neg(h);
    W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[0]), sx + sx);
    std::memset(reinterpret_cast<void*>(rd + offsetof(RenderDevice, screen_to_clip.rows[0].y)), 0, 0x10);
    W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[1].y), sy + sy);
    std::memset(reinterpret_cast<void*>(rd + offsetof(RenderDevice, screen_to_clip.rows[1].z)), 0, 0x10);
    W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[2].z), 0xbf800000u);
    W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[2].w), 0);
    W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[3]), neg(w * sx));
    W<float>(rd + offsetof(RenderDevice, screen_to_clip.rows[3].y), neg(h * sy));
    W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[3].z), 0x80000000u);
    W<u32>(rd + offsetof(RenderDevice, screen_to_clip.rows[3].w), 0x3f800000u);
    UpdateBuffer(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, screen_constant_buffer)), rd + offsetof(RenderDevice, screen_to_clip));
}
/// A mesh's buffers bound (its RenderTexture holder made once), and its texture at ctx + 0x580.
void BindMesh(u64 rd, u64 mesh) {
    u64 holder = R<u64>(mesh + offsetof(MeshBuffer, holder));
    if (holder == 0) {
        holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(MeshBufferHolder));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::LightBufferConstruct))(holder);
        W<u64>(holder, Global(At::BufferHolderFunctions));
        W<u64>(holder + offsetof(MeshBufferHolder, buffers), 0);
        reinterpret_cast<Call2>(Global(At::SetBufferHolder))(holder, mesh);
        W<u64>(mesh + offsetof(MeshBuffer, holder), holder);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::MakeBufferHolder))(holder, R<u64>(rd + offsetof(RenderDevice, context)), mesh, 0);
    }
    const u64 buffers = R<u64>(holder + offsetof(MeshBufferHolder, buffers));
    const u64 vertices = R<u64>(R<u64>(buffers + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
    const u64 index_object = R<u64>(buffers + offsetof(GpuBuffers, index_object));
    const u64 indices = index_object != 0 ? R<u64>(index_object + offsetof(GpuBufferObject, buffer)) : 0;
    const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(g + offsetof(GraphicsContext, vertex_buffers), R<u64>(vertices + offsetof(GpuBuffer, buffer)));
    W<u32>(g + offsetof(GraphicsContext, vertex_strides), R<u32>(vertices + offsetof(GpuBuffer, stride)));
    W<u32>(g + offsetof(GraphicsContext, vertex_offsets), 0);
    W<u64>(g + offsetof(GraphicsContext, index_buffer), indices != 0 ? R<u64>(indices + offsetof(GpuBuffer, buffer)) : 0);
    W<u64>(g + offsetof(GraphicsContext, index_format), 0x39);
    const u64 texture = R<u64>(R<u64>(holder + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, other_object));
    if (texture != 0 && R<u64>(texture + offsetof(GpuBufferObject, buffer)) != 0) {
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_shader_views), R<u64>(R<u64>(texture + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view)));
    }
}
} // namespace

u64 PS4_SYSV_ABI UiSprites(GuestHooks::MidContext* c) {
    const u64 rd = c->r13, view = c->r10, sp = c->rsp, e = c->r12;
    const auto states = [&](u32 layout, u32 vs, u32 ps) {
        const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
        if (R<u64>(g + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1]))) {
            W<u64>(g + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
            W<u8>(g + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        SetBlend(rd, offsetof(RenderDevice, blend_states[1]));
        SetDepthStencil(rd, offsetof(RenderDevice, depth_stencil_states[1]), 0);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + layout));
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, vertex_shader), R<u64>(rd + vs), 1);
        SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + ps), 2);
    };
    if (R<u32>(view + offsetof(RenderView, draw_lists[DrawList::screen_overlay].count)) != 0) {
        states(offsetof(RenderDevice, vertex_layouts[1]), offsetof(RenderDevice, vertex_shaders[38].shader), offsetof(RenderDevice, pixel_shaders[17].shader));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u32)>(Global(At::DrawPassList))(rd, view, 0x10, 2);
        s28_list.fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u32>(sp + offsetof(SceneStack, pass_value_c)) == 0 && R<u8>(rd + offsetof(RenderDevice, hdr_output)) == 0) {
        const u64 g = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(g + offsetof(GraphicsContext, target_count), 4);
        W<u64>(g + offsetof(GraphicsContext, target_views), R<u64>(rd + offsetof(RenderDevice, back_buffer_view)));
        std::memset(reinterpret_cast<void*>(g + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
        W<u8>(g + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(g + offsetof(GraphicsContext, depth_view), 0);
        W<u8>(g + offsetof(GraphicsContext, depth_view_changed), 1);
        W<u32>(g + offsetof(GraphicsContext, viewport_count), 1);
        W<u32>(g + offsetof(GraphicsContext, viewports[0].x), 0);
        W<u32>(g + offsetof(GraphicsContext, viewports[0].y), 0);
        W<float>(g + offsetof(GraphicsContext, viewports[0].width), R<float>(sp + offsetof(SceneStack, pass_value_b)));
        W<float>(g + offsetof(GraphicsContext, viewports[0].height), R<float>(sp + offsetof(SceneStack, pass_value_a)));
        W<u32>(g + offsetof(GraphicsContext, viewports[0].min_depth), 0);
        W<u32>(g + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
        W<u8>(g + offsetof(GraphicsContext, viewports_changed), 1);
        if (R<u32>(rd + offsetof(RenderDevice, scene_in_back_buffer)) == 0) {
            std::memcpy(reinterpret_cast<void*>(sp + offsetof(SceneStack, output_clear_value[0])), reinterpret_cast<const void*>(Global(At::UiSpriteConstants)), 0x10);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::ClearRtv))(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, back_buffer_view)), sp + offsetof(SceneStack, output_clear_value[0]));
            s28_cleared.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (R<u32>(view + offsetof(RenderView, ui_batches.count)) != 0) {
        ScreenToClip(rd);
        states(offsetof(RenderDevice, vertex_layouts[1]), offsetof(RenderDevice, vertex_shaders[1].shader), offsetof(RenderDevice, pixel_shaders[1].shader));
        u64 previous_mesh = 0;
        W<u64>(sp + offsetof(SceneStack, pass_value_g), 0);
        for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, ui_batches.count)); ++i) {
            const u64 batch = R<u64>(R<u64>(view + offsetof(RenderView, ui_batches.data)) + 8ull * static_cast<s32>(i));
            const u64 texture = R<u64>(batch);
            if (R<u32>(texture + offsetof(GameTexture, load_state)) >= 2) {
                if (!t_defer_consume) {
                    ReleaseRef32(texture);
                    s28_released.fetch_add(1, std::memory_order_relaxed);
                } else {
                    c_deferred_releases.fetch_add(1, std::memory_order_relaxed);
                    Collect(texture);
                }
                continue;
            }
            const u64 mesh = R<u64>(batch + offsetof(UiBatch, mesh));
            if (mesh != previous_mesh) {
                if (mesh == 0) {
                    continue;
                }
                BindMesh(rd, mesh);
                previous_mesh = R<u64>(batch + offsetof(UiBatch, mesh));
                W<u64>(sp + offsetof(SceneStack, pass_value_g), previous_mesh);
            }
            const u64 tex = R<u64>(batch);
            const u32 format = R<u32>(tex + offsetof(GameTexture, format));
            const u32 ps = (format == 0x54 || format == 0x1f) ? offsetof(RenderDevice, pixel_shaders[2].shader) : (format == 0x50 ? offsetof(RenderDevice, pixel_shaders[3].shader) : offsetof(RenderDevice, pixel_shaders[1].shader));
            SetShader(R<u64>(rd + offsetof(RenderDevice, context)), offsetof(GraphicsContext, pixel_shader), R<u64>(rd + ps), 2);
            W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views), GpuView(rd, R<u64>(batch)));
            if (!t_defer_consume) {
                ReleaseRef32(R<u64>(batch));
            } else {
                c_deferred_releases.fetch_add(1, std::memory_order_relaxed);
                    Collect(R<u64>(batch));
            }
            const u8 kind = R<u8>(batch + offsetof(UiBatch, primitive_kind));
            Topology(rd, R<u32>(Global(At::PartTopologies) + 4ull * kind));
            const u32 n = R<u32>(batch + offsetof(UiBatch, primitive_count));
            const u32 count = kind == 0 ? n * 3 : kind == 1 ? n + 2 : kind == 2 ? n * 2 : kind == 3 ? n : 0;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(R<u64>(rd + offsetof(RenderDevice, context)), count, R<u32>(batch + offsetof(UiBatch, first_vertex)));
            s28_sprites.fetch_add(1, std::memory_order_relaxed);
        }
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_shader_views), 0);
    }
    c->r10 = view;
    c->r12 = R<u64>(sp + offsetof(SceneStack, tile_targets));
    c->r13 = rd;
    (void)e;
    s28_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::UiSpritesEnd);
}

namespace {
/// Stage 2 census of the object system's item list (count + 0x40, items + 0x20, 0x50 bytes each): who sees how many, and whether the second
/// image sees the first image's items with more appended (a list the game thread fills while the tick renders) or a rewritten list.
std::atomic<u64> ol_tick_n[3]{}, ol_tick_sum[3]{}, ol_img_n[3]{}, ol_img_sum[3]{}, ol_prefix_same{0}, ol_prefix_differ{0}, ol_shrunk{0};
u32 ol_img0_count = 0;
u64 ol_img0_hash = 0;
u64 ObjectSystem() {
    const u64 core = R<u64>(Global(At::App));
    if (core == 0) {
        return 0;
    }
    const u64 holder = R<u64>(core + offsetof(GameApp, particle_manager));
    return holder != 0 ? R<u64>(holder) : 0;
}
u64 HashBytes(u64 address, u64 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u64 k = 0; k + 8 <= n; k += 8) {
        h = (h ^ R<u64>(address + k)) * 0x100000001b3ull;
    }
    return h;
}
} // namespace

void SampleObjectListAtTick(bool twin) {
    const u64 system = ObjectSystem();
    if (system == 0) {
        return;
    }
    const u32 i = twin ? 1 : 0;
    ol_tick_n[i].fetch_add(1, std::memory_order_relaxed);
    ol_tick_sum[i].fetch_add(R<u32>(system + offsetof(ObjectTable, count)), std::memory_order_relaxed);
}

namespace {
/// Stage 2 publication of the object id buffers' data: one copy per frame data side, written by SceneDraw (which first waited for that side
/// to be free, state 3) and read by RenderScene's A6b-a for the frame it renders. Same rules as FillIdBuffer.
struct PublishedIds {
    u64 fd = 0;
    u32 sized = 0, count = 0;
    std::vector<u32> groups[2]; ///< count x uint4
    std::vector<u32> singles;   ///< count x uint
};
PublishedIds g_published[2];
std::atomic<u64> pub_made{0}, pub_used{0}, pub_no_slot{0};
} // namespace

void PublishObjectIds(u32 side, u64 fd) {
    if (side > 1) {
        return;
    }
    PublishedIds& p = g_published[side];
    p.fd = 0;
    if (!Core::TestDelay::PublishIds()) {
        return;
    }
    const u64 system = ObjectSystem();
    if (system == 0) {
        return;
    }
    const float epsilon = R<float>(Global(At::Epsilon));
    SpinLock lock{system + offsetof(ObjectTable, lock)};
    lock.Take();
    p.sized = R<u32>(system + offsetof(ObjectTable, sized_count));
    p.count = R<u32>(system + offsetof(ObjectTable, count));
    const u64 items = R<u64>(system + offsetof(ObjectTable, entries));
    for (u32 kind = 0; kind < 2; ++kind) {
        p.groups[kind].assign(4ull * p.count, 0u);
    }
    p.singles.assign(p.count, 0u);
    for (u32 i = 0; i < p.count; ++i) {
        const u64 item = items + sizeof(ObjectTableEntry) * i;
        for (u32 kind = 0; kind < 2; ++kind) {
            u32 n = 0;
            for (u32 slot = 0; slot < 4; ++slot) {
                const u64 object = R<u64>(item + offsetof(ObjectTableEntry, groups) + sizeof(u64) * 4 * kind + 8ull * slot);
                if (CountsInGroup(object, epsilon)) {
                    p.groups[kind][4ull * i + n] = (R<u32>(object + offsetof(TableObject, group_id)) + 1) & 0xffff;
                    ++n;
                }
            }
        }
        const u64 object = R<u64>(item + offsetof(ObjectTableEntry, single_object));
        if (object != 0 && (R<u8>(object + offsetof(TableObject, state_flags)) & 1) != 0 && R<s32>(object + offsetof(TableObject, single_id)) >= 0) {
            p.singles[i] = (R<u32>(object + offsetof(TableObject, single_id)) + 1) & 0xffff;
        }
    }
    lock.Give();
    p.fd = fd;
    pub_made.fetch_add(1, std::memory_order_relaxed);
}

namespace {
/// The published ids for the frame data that holds `view` (the view slots live inside the frame data), or nullptr.
const PublishedIds* PublishedFor(u64 view) {
    for (const PublishedIds& p : g_published) {
        if (p.fd != 0 && view >= p.fd && view < p.fd + sizeof(FrameData)) {
            return &p;
        }
    }
    return nullptr;
}

/// FillIdBuffer from the published copy.
void FillIdBufferPublished(u64 rd, u64 sp, const PublishedIds& p, u32 kind) {
    const u32 bytes = kind == 2 ? p.sized << 2 : p.sized << 4;
    if (bytes == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    const u64 buffer = R<u64>(rd + offsetof(RenderDevice, object_id_buffers) + 8ull * kind);
    if (reinterpret_cast<MapFn>(Vcall(ctx, offsetof(ContextFunctions, map_for_writing)))(ctx, buffer, 0, 4, 0, bytes, sp + offsetof(SceneStack, scratch_b[0])) < 0) {
        ids_map_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 out = R<u64>(sp + offsetof(SceneStack, scratch_b[0]));
    const u32 count = std::min(p.count, p.sized);
    if (kind == 2) {
        std::memcpy(reinterpret_cast<void*>(out), p.singles.data(), 4ull * count);
    } else {
        std::memcpy(reinterpret_cast<void*>(out), p.groups[kind].data(), sizeof(ObjectGroupIds) * count);
    }
    reinterpret_cast<UnmapFn>(Vcall(ctx, offsetof(ContextFunctions, unmap)))(ctx, buffer, 0);
    ids_items.fetch_add(count, std::memory_order_relaxed);
    if (kind == 2) {
        if (const u32 image = Core::TestDelay::TwinImageNow(); image < 2) {
            ids_items_image[image].fetch_add(count, std::memory_order_relaxed);
        }
    }
}
} // namespace

void SampleObjectListAtSceneDraw() {
    if (const u64 system = ObjectSystem(); system != 0) {
        ol_tick_n[2].fetch_add(1, std::memory_order_relaxed);
        ol_tick_sum[2].fetch_add(R<u32>(system + offsetof(ObjectTable, count)), std::memory_order_relaxed);
    }
}

void ReleaseCollected() {
    for (const u64 object : g_collected) {
        ReleaseRef32(object);
    }
    c_collected_released.fetch_add(g_collected.size(), std::memory_order_relaxed);
    g_collected.clear();
}

u64 PS4_SYSV_ABI ObjectIdBuffers(GuestHooks::MidContext* c) {
    if (const u64 system = ObjectSystem(); system != 0) { // stage 2 census
        SpinLock lock{system + offsetof(ObjectTable, lock)};
        lock.Take();
        const u32 count = R<u32>(system + offsetof(ObjectTable, count));
        const u64 items = R<u64>(system + offsetof(ObjectTable, entries));
        const u32 image = Core::TestDelay::TwinImageNow();
        const u32 slot = image < 2 ? image : 2;
        ol_img_n[slot].fetch_add(1, std::memory_order_relaxed);
        ol_img_sum[slot].fetch_add(count, std::memory_order_relaxed);
        if (image == 0) {
            ol_img0_count = count, ol_img0_hash = items != 0 ? HashBytes(items, sizeof(ObjectTableEntry) * count) : 0;
        } else if (image == 1) {
            if (count < ol_img0_count) {
                ol_shrunk.fetch_add(1, std::memory_order_relaxed);
            } else if (items != 0 && HashBytes(items, sizeof(ObjectTableEntry) * ol_img0_count) == ol_img0_hash) {
                ol_prefix_same.fetch_add(1, std::memory_order_relaxed);
            } else {
                ol_prefix_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        lock.Give();
    }
    SceneRecordsVerifyEnd(c); // S4's verify end sits at this address
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    bool features = false;
    for (const u32 offset : {u32{offsetof(RenderView, draw_lists[DrawList::object_id].count)}, u32{offsetof(RenderView, draw_lists[DrawList::object_id + 1].count)}, u32{offsetof(RenderView, draw_lists[DrawList::object_id + 2].count)}, u32{offsetof(RenderView, draw_lists[DrawList::object_id + 3].count)}, u32{offsetof(RenderView, draw_lists[DrawList::object_id + 4].count)}, u32{offsetof(RenderView, draw_lists[DrawList::object_id + 5].count)}}) {
        features |= R<u32>(view + offset) != 0;
    }
    const u64 system = features ? R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, particle_manager))) : 0;
    const PublishedIds* published = system != 0 && Core::TestDelay::PublishIds() ? PublishedFor(view) : nullptr;
    if (system != 0 && Core::TestDelay::PublishIds() && published == nullptr) {
        pub_no_slot.fetch_add(1, std::memory_order_relaxed);
    }
    if (published != nullptr) { // stage 2: the ids published at this frame's SceneDraw
        W<u64>(sp + offsetof(SceneStack, render_device), rd);
        W<u64>(sp + offsetof(SceneStack, pass_value_f), system);
        for (u32 kind = 0; kind < 3; ++kind) {
            FillIdBufferPublished(rd, sp, *published, kind);
        }
        pub_used.fetch_add(1, std::memory_order_relaxed);
        ids_frames.fetch_add(1, std::memory_order_relaxed);
    } else if (system != 0) {
        W<u64>(sp + offsetof(SceneStack, render_device), rd);
        W<u64>(sp + offsetof(SceneStack, pass_value_f), system);
        SpinLock lock{system + offsetof(ObjectTable, lock)};
        const float epsilon = R<float>(Global(At::Epsilon));
        for (u32 kind = 0; kind < 3; ++kind) {
            FillIdBuffer(rd, sp, system, lock, kind, epsilon);
        }
        ids_frames.fetch_add(1, std::memory_order_relaxed);
    }
    c->r13 = rd;
    c->rcx = c->rbx = view;
    return Global(At::ObjectIdBuffersEnd);
}

nlohmann::json Report() {
    return {{"legacy", false},
            {"s3_light_records", {{"frames", s3_frames.load()}, {"lights", s3_lights.load()}, {"second_buffer", s3_second.load()}, {"projectors", s3_projectors.load()},
                                  {"verify_frames", s3_verify_frames.load()}, {"verify_records", s3_verify_records.load()}, {"verify_exact", s3_verify_exact.load()},
                                  {"verify_close", s3_verify_close.load()}, {"verify_differ", s3_verify_differ.load()}, {"first_differ_offset", s3_first_differ_offset.load()}}},
            {"deferred_releases", c_deferred_releases.load()}, {"collected", c_collected.load()}, {"collected_released", c_collected_released.load()},
            {"s10_extra_image_skipped", c_s10_extra_skipped.load()},
            {"s28_ui", {{"frames", s28_frames.load()}, {"list", s28_list.load()}, {"sprites", s28_sprites.load()}, {"released", s28_released.load()},
                        {"cleared", s28_cleared.load()}}},
            {"s27_overlay_lists", {{"frames", s27_frames.load()}, {"lists", s27_lists.load()}, {"spheres", s27_spheres.load()}}},
            {"s26_overlay", {{"frames", s26_frames.load()}, {"items", s26_items.load()}, {"holders", s26_holders.load()}}},
            {"s25_final_copy", {{"frames", s25_frames.load()}, {"waits", s25_waits.load()}, {"post", s25_post.load()}, {"engine", s25_engine.load()},
                                {"debug", s25_debug.load()}}},
            {"s24_final_aa", {{"frames", s24_frames.load()}, {"pro", s24_pro.load()}, {"mode0", s24_modes[0].load()}, {"mode1", s24_modes[1].load()},
                              {"mode2", s24_modes[2].load()}, {"mode3", s24_modes[3].load()}, {"mode4", s24_modes[4].load()}, {"other", s24_modes[5].load()},
                              {"smaa", s24_smaa.load()}, {"temporal", s24_temporal.load()}}},
            {"s23_post_filters", {{"frames", s23_frames.load()}, {"filters", s23_filters.load()}}},
            {"s22_bent_normals", {{"frames", s22_frames.load()}, {"pixel", s22_pixel.load()}, {"compute", s22_compute.load()}, {"cleared", s22_cleared.load()},
                                  {"resized", s22_resized.load()}}},
            {"s21_late_callbacks", {{"frames", s21_frames.load()}, {"bit3", s21_bit3.load()}, {"bit4", s21_bit4.load()}, {"fullscreen", s21_fullscreen.load()},
                                    {"cuts", s21_cuts.load()}}},
            {"s20_temporal", {{"frames", s20_frames.load()}, {"forward", s20_forward.load()}, {"resolve", s20_resolve.load()}}},
            {"s19_transparents", {{"frames", s19_frames.load()}, {"callbacks", s19_callbacks.load()}, {"gpu_jobs", s19_gpu_jobs.load()}}},
            {"s18b_late_decals", {{"frames", s18b_frames.load()}, {"depth_flag", s18b_depth_flag.load()}, {"shadow_mask", s18b_shadow_mask.load()}, {"boxes", s18b_boxes.load()},
                                  {"forward", s18b_forward.load()}}},
            {"s18a_fog_apply", {{"frames", s18a_frames.load()}, {"applied", s18a_applied.load()}}},
            {"s17b_fog_passes", {{"frames", s17b_frames.load()}, {"march", s17b_march.load()}, {"rebuilds", s17b_rebuilds.load()}, {"errors", s17b_errors.load()}}},
            {"s17_fog_constants", {{"frames", s17_frames.load()}, {"fog", s17_fog.load()}, {"lit_slots", s17_lit_slots.load()}, {"verify_frames", s17_verify_frames.load()}, {"verify_words", s17_verify_words.load()}, {"verify_differ", s17_verify_differ.load()}, {"verify_first", s17_verify_first.load()}}},
            {"s16_forward", {{"frames", s16_frames.load()}, {"forward_passes", s16_forward.load()}, {"fullscreen", s16_fullscreen.load()}}},
            {"s15_ambient_occlusion", {{"frames", s15_frames.load()}, {"second_pass", s15_second_pass.load()}, {"ssao", s15_ssao.load()}, {"ao_plain", s15_ao_plain.load()},
                                       {"ao_shadowed", s15_ao_shadowed.load()}, {"jitter", s15_jitter.load()}}},
            {"s14_lighting", {{"frames", s14_frames.load()}, {"lit", s14_lit.load()}, {"first_compute", s14_first_compute.load()}, {"first_pixel", s14_first_pixel.load()},
                              {"second_compute", s14_second_compute.load()}, {"second_pixel", s14_second_pixel.load()}, {"special", s14_special.load()}}},
            {"s13_light_cull", {{"frames", s13_frames.load()}, {"depth_flag", s13_depth_flag.load()}, {"callbacks", s13_callbacks.load()}}},
            {"s12_sky", {{"frames", s12_frames.load()}, {"no_sky", s12_no_sky.load()}, {"mesh", s12_mesh.load()}, {"atmosphere_by_engine", s12_atmosphere_engine.load()},
                         {"atmosphere", s12_atmosphere.load()}, {"clouds", s12_clouds.load()}, {"verify_frames", s12v_frames.load()}, {"verify_exact_words", s12v_exact.load()},
                         {"verify_differ_words", s12v_differ.load()}, {"verify_first_offset", s12v_first_offset.load()}}},
            {"s11_shadow_masks", {{"frames", s11_frames.load()}, {"spot_boxes", s11_spot_boxes.load()}}},
            {"s10_particles", {{"frames", s10a_frames.load()}, {"simulations", s10a_simulations.load()}, {"emitters", s10a_emitters.load()},
                               {"direct_constants", {{"writes", constants_direct.load()}, {"not_plain", constants_not_plain.load()}, {"checked", constants_checked.load()}, {"different", constants_different.load()}, {"source_written_meanwhile", constants_source_moved.load()}, {"as_the_last_time", constants_as_before.load()}}},
                               {"group_dispatches", s10_group_dispatches.load()}}},
            {"s9_async_label", {{"frames", s9_frames.load()}}},
            {"s8_cascade_constants", {{"frames", s8_frames.load()}, {"verify_frames", s8v_frames.load()}, {"verify_words", s8v_words.load()}, {"verify_exact", s8v_exact.load()},
                                      {"verify_close_1e5", s8v_close.load()}, {"verify_differ", s8v_differ.load()}, {"max_relative_error", s8v_max_error_e9.load() * 1e-9}}},
            {"s7_deferred_decals", {{"frames", s7_frames.load()}, {"decals", s7_decals.load()}, {"frames_with_decals", s7_frames_with.load()},
                                    {"without_textures", s7_no_textures.load()}}},
            {"s6_gbuffer_second", {{"frames", s6_frames.load()}, {"scene_lists", s6_scene_lists.load()}, {"z_passes", s6_zpasses.load()}}},
            {"s5_gbuffer_first", {{"frames", s5_frames.load()}, {"async_posts", s5_async_posts.load()}, {"label_waits", s5_waits.load()}, {"z_passes", s5_zpasses.load()},
                                  {"gbuffer_lists", s5_gbuffer.load()}}},
            {"s4_verify", {{"frames", s4v_frames.load()}, {"checked", s4v_checked.load()}, {"differ", s4v_differ.load()}, {"first_part", s4v_first_part.load()}, {"index_reset_outside", s4v_index_reset.load()},
                           {"part_differ", [] { nlohmann::json a = nlohmann::json::array(); for (auto& x : s4v_part_differ) a.push_back(x.load()); return a; }()}}},
            {"s4_scene_records", {{"frames", s4_frames.load()}, {"probes", s4_probes.load()}, {"items", s4_items.load()}, {"decals", s4_decals.load()},
                                  {"decal_lights", s4_decal_lights.load()}}},
            {"s2_scene_setup", {{"frames", s2_frames.load()}}},
            {"s1_cascade_shadows", {{"frames", s1_frames.load()}, {"clears", s1_clears.load()}, {"static_copies", s1_static_copies.load()}, {"z_passes", s1_zpasses.load()}}},
            {"a6b_a_object_ids", {{"frames", ids_frames.load()}, {"items", ids_items.load()}, {"items_image0", ids_items_image[0].load()}, {"items_image1", ids_items_image[1].load()}, {"list", {{"tick_n", {ol_tick_n[0].load(), ol_tick_n[1].load(), ol_tick_n[2].load()}}, {"tick_sum", {ol_tick_sum[0].load(), ol_tick_sum[1].load(), ol_tick_sum[2].load()}}, {"img_n", {ol_img_n[0].load(), ol_img_n[1].load(), ol_img_n[2].load()}}, {"img_sum", {ol_img_sum[0].load(), ol_img_sum[1].load(), ol_img_sum[2].load()}}, {"published", {{"made", pub_made.load()}, {"used", pub_used.load()}, {"no_slot", pub_no_slot.load()}}}, {"prefix_same", ol_prefix_same.load()}, {"prefix_differ", ol_prefix_differ.load()}, {"shrunk", ol_shrunk.load()}}}, {"map_failed", ids_map_failed.load()}}}};
}

} // namespace Core::NativeRenderScene
