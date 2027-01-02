// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <span>
#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/output/native_vkb_fg_camera.h"
#include "arico/output/output_frame.h"
#include "arico/vk/scene_rules.h"
#include "arico/vk/vk_common.h"

namespace Core::Vk {
class Context;
}
/// Anti-aliasing on the game's own targets and motion vectors, as their renderer's "game motion" path.
/// The motion pass (pixel shader 5fce13a4) gives the scene colour (target 0), the game's motion vectors (target 2) and the scene depth; right before the
/// post-processing combine (compute 252f2091) the AA runs and writes its result back into the scene colour, so the game's post, tonemap and interface go on
/// unchanged; the game's SMAA (vertex shader 0a449aef) is cleared instead of drawn while it runs. TLG_VKB_AA turns it on (off by default): fsr3, fsr4 (FSR 4,
/// native_vkb_fsr4.h), dlaa, xess (XeSS native AA, Windows: native_vkb_xess_glue.h; TLG_VKB_XESS=0 the old way: FSR 3.1 with a notice), taa (issue 57: the TAA shader of the Classic Engine, the renderer up to v0.99.3, native size; TLG_VKB_TAA=0 the old way: a fault line and FSR 3.1), or auto (the launcher on a fresh launch: DLAA if DLSS is installed, else FSR 4 on an RDNA 4 card, else FSR 3.1).
namespace Core::Vkb::Aa {

constexpr u64 MotionPassPs = 0x5fce13a4;
using Vk::CombineCs, Vk::SmaaVs;

void Init(const Core::Vk::Context& instance);
/// F2b G6: frame generation made a frame in the last 0.5 s
[[nodiscard]] bool FgGenerating();
/// The length of the game's motion blur for this frame: half of `length` while frame generation runs (TLG_FG_BLUR_HALF=0: always `length`).
[[nodiscard]] float BlurLength(float length);
/// The chosen AA (none: false); one relaxed load
[[nodiscard]] bool On();
/// F2b: the motion pass's attachments, the frame's cut and the combine are needed: an AA runs, or frame generation is on (with or without an AA)
[[nodiscard]] bool FgInputsWanted();
/// Live switching: the game's render thread, at the combine's capture: reads the in-game Anti-aliasing choice; a change makes SwitchDue true until
/// BeforeCombine (recording thread) switches the AA
void FollowMenu();
[[nodiscard]] bool SwitchDue();
/// On, not failed, and run at least once (the game's SMAA is cleared only then)
[[nodiscard]] bool Running();
/// Recording thread, at a draw of the game's SMAA edge weights (vertex shader SmaaVs): true = clear the weights instead of drawing them (the SMAA
/// blend then passes the picture through), as the Classic Engine's TemporalUpscaler::SkipGameSmaa did: while our AA runs, and with the anti-aliasing
/// row's Off (no anti-aliasing at all: upscaler off, the game's SMAA off, native size, no DLAA), read live. Counted per decision (Report "game_smaa").
/// TLG_VKB_SMAA_ROW_OFF=0: the old rule (cleared only while our AA runs; with the row's Off the game's SMAA was still drawn)
[[nodiscard]] bool ClearGameSmaa();
/// The same answer without counting it
[[nodiscard]] bool GameSmaaLeftOut();
/// TLG_VKB_SMAA_ROW_OFF (default on): with it off, the old rule above and the lean draw path may take the SMAA draw while our AA is off
[[nodiscard]] bool SmaaRowOffSwitch();
/// Recording thread, recording lock held: a draw of the motion pass with its pass's attachments (colours, then depth)
void NoteMotionPass(std::span<const vk::Image> attachments, u32 color_count, bool has_depth);
/// F2b: the motion pass is found by its one draw, the sky (MotionPassPs); a frame without a sky in view has no such draw, but its G-buffer passes still write
/// the motion image. The learned motion image (0: none yet), and a pass (any recording thread) that writes it: the combine then runs on the learned images.
[[nodiscard]] u64 MotionImageHandle();
void NoteMotionWritten();
/// Recording thread, recording lock held, outside a pass: right before the combine dispatch. Records the AA when this frame's inputs are known.
/// `jitter`: the sub-pixel offset this frame's scene geometry was drawn with (OnCombineQueued); `fg_camera`: its camera for DLSS frame generation
/// (FgCamera::Take, null: none), carried to the frame's frame generation inputs (TakeFgInputs); `queued_ns`: when the game queued the combine (steady clock, 0: not known)
void BeforeCombine(vk::CommandBuffer cmd, std::array<float, 2> jitter, bool camera_cut = false, std::shared_ptr<const FgCamera::Frame> fg_camera = nullptr,
                   u64 queued_ns = 0);
/// The engine's camera cut travels with its frame. The game's render thread starts each frame with BeginRecording and the frame's FrameData, then
/// records that frame: its targets, its scene, its combine. From one such call to the next the frame is open on that thread (`frame`), and `cut_of(frame)` reads
/// the engine's camera-cut flag of that frame (FrameData + 0x31ea8: 1 set by SnapshotToFrameData on a cut request or a paused step, 2 by RenderFrame when it made
/// the targets again; RenderScene clears its own TAA history then). Nothing is shared: a BeginRecording of another thread cannot change the cut of this frame.
using CutOf = bool (*)(u64 frame);
void OpenFrame(CutOf cut_of, u64 frame);
/// A BeginRecording without a FrameData (the engine's second call of a frame, on a job worker): it starts no frame (counted)
void StartWithoutFrame();
/// The thread that records the frame, at the combine's capture: the cut of the frame open on this thread, read now (the flag as the frame's own scene code reads
/// it in this frame), or of an earlier frame of this thread that had no combine; carried to BeforeCombine in the dispatch's notes, for the AA and frame
/// generation alike
[[nodiscard]] bool TakeFrameCut();
/// F1c, the game's render thread (in game order): the motion pass's depth view (the scene depth), a draw's jitter (scene geometry writing that depth, and
/// later draws of a mesh drawn so in this frame: water over its own pre-pass), and the combine queued: returns the frame's jitter, then advances it (Halton 2, 3)
void NoteSceneDepth(u64 depth_view_id);
/// Is `depth_view_id` one of the (two alternating) scene depths
[[nodiscard]] bool IsSceneDepth(u64 depth_view_id);
/// F1c: the per-frame jitter state: the frame's number (combines queued so far), its jitter and the two scene depth ids. Written by the game's render thread
/// only (NoteSceneDepth, OnCombineQueued). A pass handed to a worker (native_zpass_gen P1/P2) belongs to the frame it was handed over in, but the render thread
/// does not wait for the worker: it may queue the frame's combine (the next frame's jitter, the end of the frame's mesh memory) while the worker still draws.
/// So the render thread takes the state at the hand-over (TakeFrameState) and the worker's draws use that copy (UseFrameState). TLG_VKB_AA_PASS_FRAME=0: the
/// old way (workers read the live state, one mesh set shared by all drawing threads and cleared at the combine)
using FrameState = Device::PassFrame;
/// The game's render thread, at a pass hand-over
[[nodiscard]] FrameState TakeFrameState();
/// A pass worker, around the pass: its draws take `state` (the hand-over's) until UseFrameState(nullptr)
void UseFrameState(const FrameState* state);
/// Upstream's rule (their vk_rasterizer.cpp): geometry drawn with the scene depth is jittered, writing it or only testing against it (the boy's skin, hair and eye
/// passes test without writing: unjittered they flickered against the jittered depth, owner play 2026-11-16), except volumes that sample a scene depth (decals,
/// lights rebuild positions from it); a redraw of a mesh drawn jittered with depth writes takes the shift too.
[[nodiscard]] bool DrawJitter(u64 depth_view_id, bool depth_write, bool geometry, bool samples_depth, u64 mesh_key, std::array<float, 2>& jitter);
/// Issue 54: the redraw rule above knows a mesh by its index data (the first index's address and the index count), as the Classic Engine did; switch
/// TLG_VKB_AA_MESH_KEY (=0: the old key, the counts and the vertex shader)
[[nodiscard]] bool MeshKeySwitch();
[[nodiscard]] std::array<float, 2> OnCombineQueued();
[[nodiscard]] nlohmann::json Report();

/// Issue 188 (render resolution): the launcher's Quality row makes the game draw its scene and post-processing at a smaller size (TLG_RENDER_RESOLUTION, below
/// TLG_RESOLUTION_PATCH on both sides) and enlarge the finished frame with its own pass (this pixel shader, "PS_Upscale" in the Classic Engine). With DLSS, XeSS, FSR 3.1
/// or FSR 4 chosen, the AA then does not run at the combine; it takes the place of that pass, as the Classic Engine's upscale did: the finished frame, the game's
/// motion vectors and depth are upscaled into the pass's target. With the AA off (Upscale method "Built-in") or TAA (native size only, as in the Classic Engine), the game's own
/// pass enlarges. Supersampling (a render size above the output) needs nothing here: the game's pass shrinks the larger frame. Switch TLG_VKB_UPSCALE=0: the
/// old way (the launcher draws at the output size under Arico Engine; the engine never upscales)
constexpr u64 UpscalePs = 0xf5fe28e2;
/// Render size below the output size (both sides) and the switch on: the game's enlarge pass goes through DrawJob::Run (no batch), which asks RunUpscale
[[nodiscard]] bool UpscaleSession();
/// Recording thread, recording lock held, in the game's enlarge draw before its pass begins: `reads` are the colour images the draw samples (its target aside;
/// the game's finished frame is the 8-bit RGBA one at the render size, picked here), `target` its colour target.
/// True: the chosen AA upscaled this frame into `target` and the draw is not made (counted: upscale.draws_replaced); false: the game's own pass draws
bool RunUpscale(vk::CommandBuffer cmd, std::span<const vk::Image> reads, vk::Image target);
/// HDR output (render device + 0x18a51): the engine does not draw the enlarge pass above; RenderScene's HDR tail draws one pass (VS render device + 0x838, PS + 0xff8,
/// part of RenderSceneCall) that reads the HDR scene result at the render size and writes the display buffer (A2R10G10B10, PQ) at the output size, after
/// the interface. That pass is the upscale point here: `reads` are the colour images it samples; the HDR result (the float one at the motion size) is upscaled by
/// the chosen AA into our output-size image, whose view comes back in `upscaled` with `source` the image it stands for: the draw then samples it in place of
/// `source`, so the engine's own HDR encode runs at the output size. False: the draw runs as the engine made it (counted: upscale.hdr_*)
bool RunUpscaleHdr(vk::CommandBuffer cmd, std::span<const vk::Image> reads, vk::Image& source, vk::ImageView& upscaled);
/// HDR output: the game draws its interface into the render-size float frame (B10G11R11) with an output-size viewport, before the HDR output pass (only its
/// top-left part fits, then the enlarge blows it up: big, cut-off text). True: a draw of that kind (any thread; `width` its first viewport's, not
/// clip-disabled; an upscale session, whether the AA upscales or not). Such draws go alone (no lean/batch path). Switch TLG_VKB_HDR_UI=0: off (the old
/// way); TLG_VKB_HDR_UI_ENLARGE=0: only when the AA upscales (before issue 347)
/// `count`: the call made when the draw is recorded into its pass (once per draw): a draw left in the render-size frame with HDR on in a session is counted
[[nodiscard]] bool HdrUiDraw(float width, bool clip_disabled, bool count = false);
/// Recording thread, recording lock held, before such a draw's pass begins: `frame` its colour target (the float frame), `depth` its depth target (null: none).
/// The first call of a frame upscales the frame into an output-size float image of ours (the AA's upscale; when the AA does not upscale this frame, a
/// plain enlargement, issue 347) and readies an output-size depth/stencil stand-in; the draw then draws into those (`color` / `depth`, GENERAL, `extent`).
/// RunUpscaleHdr later samples the same image without upscaling again. False: draw as it is.
using Vk::HdrUiTargets;
bool HdrUiTarget(vk::CommandBuffer cmd, vk::Image frame, vk::Image depth, HdrUiTargets& out);
/// Issue 347: the engine's HDR output pass was recorded (every HDR frame ends with it; called after RunUpscaleHdr's place, also when its images were
/// not mapped). Marks the frame for HdrUiTarget.
void HdrOutputPassRecorded();
/// Issue 347: the game chose HDR output or SDR (output/screen_calls.cpp); HdrUiDraw enlarges frames the AA does not upscale only with HDR.
void NoteGameHdr(bool hdr);

/// F2: what frame generation reads of the newest frame the AA ran on: the scene depth and the motion in render pixels (previous - current), the jitter, the reset,
/// the camera (F2b G2) and no_interface: the finished frame before its interface (F2b G3: our copy of the final quad's target; empty: none) with that target as
/// its source (the presenter checks it is the display buffer it shows). The presenter adds the rest. False: nothing new.
/// F2b, presenter: the inputs of the frame whose display buffer is `display` (submitted; the presenter's global barrier orders it), else the newest finished ones
bool TakeFgInputs(Output::Frame& out, vk::Image display);
/// F2b G3, recording thread, recording lock held: the game's final quad (RenderScene S25, PS UpscalePs: the finished frame into the display target, the
/// interface comes after) was just drawn into `target`, or the AA upscaled into it in its place. The first one after the frame's AA copies `target` for DLSS FG.
void NoteFinalQuad(vk::CommandBuffer cmd, vk::Image target);
/// F2b G3: the presenter's count: a HUD-less frame given to DLSS FG, or not (`other_buffer`: the copy was of another display buffer than the one shown)
void NoteFgHudless(bool used, bool other_buffer);
/// F2: the presenter's counts (stats aa.frame_generation): generated frames made, presented, failures
void NoteFg(bool made, bool presented, bool failed);

/// Issue 42: the player's picture settings (tlg.ini) that the Classic Engine applied around its AA, applied here the same way. Switch
/// TLG_VKB_PICTURE_SETTINGS: unset = fsa (no scene texture bias: any negative bias makes hair and fur sparkle), 1 = all parts, 0 = the old behaviour (none), or a
/// list of letters = only those parts (measurement):
/// f = FSR 3.1 native AA when DLAA is asked for and DLSS is not installed (its DlssFallback), s = the Sharpening setting (0..100% the AA's own RCAS,
/// every 100% above one more RCAS pass: its ExtraSharpen), u = the upscale term of the scene texture bias (log2(render / output) while
/// the AA upscales), b = the Lab tab's part of that bias (together its SceneMipBias), a = the anisotropic
/// filtering setting (Core::NativeDesc::ForcedAnisotropy).
[[nodiscard]] bool PicturePart(char part);
/// FSR 4 native AA (TLG_VKB_FSR4: unset or 1 on, 0 = the old way: fsr4 runs as FSR 3.1, auto as dlaa, and the device does not ask for FSR 4's features)
[[nodiscard]] bool Fsr4Switch();
using Vk::SamplerLook;
/// `mrt_mask`: the pixel shader's colour outputs of a graphics draw (the Classic Engine's rule: 5 or more = a scene material pass, which gets the bias); 0 for compute
[[nodiscard]] SamplerLook LookFor(u32 mrt_mask);

} // namespace Core::Vkb::Aa
