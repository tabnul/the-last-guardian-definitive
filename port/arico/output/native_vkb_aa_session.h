// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <span>
#include <string>
#include <nlohmann/json_fwd.hpp>

#include "arico/output/native_vkb_aa.h"
#include "arico/output/output_frame.h"

/// What the files of our antialiasing (native_vkb_aa*.cpp) share. Nothing else includes it: the rest of the program uses native_vkb_aa.h.
///   native_vkb_aa.cpp           the choice and the hand-over, the images of the session, one frame from its inputs to its result, the report
///   native_vkb_aa_dlss.cpp      DLAA / DLSS          native_vkb_aa_xess.cpp      XeSS
///   native_vkb_aa_fsr.cpp       FSR 3.1 and FSR 4    native_vkb_aa_taa_smaa.cpp  TAA, and the rule for the game's own SMAA
///   native_vkb_aa_jitter.cpp    the camera shift of the frame's draws, the scene depth, the camera cut
///   native_vkb_aa_hdr.cpp       the upscale for the HDR output pass and the interface in HDR
///   native_vkb_aa_fg_inputs.cpp the motion in render pixels, and what frame generation reads
namespace Core::Vkb::Aa {

// ---- the choice and the hand-over (native_vkb_aa.cpp)

enum class Kind : u32 { Off, Fsr3, Dlaa, Fsr4, Taa, Xess };
/// The AA in use (the recording thread writes it, any thread reads)
[[nodiscard]] Kind Chosen();
[[nodiscard]] const char* KindName(Kind k);
/// DLAA and XeSS: a library outside the engine runs the AA (DlssGlue, XessGlue), the engine makes only the output image and the motion in render pixels
[[nodiscard]] inline bool LibraryAa() {
    return Chosen() == Kind::Dlaa || Chosen() == Kind::Xess;
}

/// The hand-over (issue 99): one route for every anti-aliasing that cannot run, at the start or on any frame. Before it each case had its own (a choice the
/// engine has no AA for, issue 57; a chosen FSR 4, issue 55; a chosen TAA, issue 57) and DLAA had none (AA off for the rest of the session). The owner's
/// rules: "the game is never left without AA" (pull request 51); a DLAA that fails falls back "to FSR 4, or FSR 3.1 where FSR 4 is not available, like the
/// old engine does" (issue 99; the old engine: the Classic Engine, the renderer up to v0.99.3). So: DLAA -> FSR 4 on a card that runs it (the Classic Engine's FSR 4 rule, IsFsr4Int8Supported), else FSR 3.1; FSR 4, TAA
/// and a choice without an AA -> FSR 3.1; FSR 3.1 itself has nothing after it (`failed`: AA off, counted). A fault (something installed or chosen that
/// does not work) is an error line and an on-screen message; the two quiet cases the owner named (DLSS not installed, FSR 4 model files not installed) are
/// an info line. The line is written once the AA that takes over is made (EnsureContext), so a chain (DLAA -> FSR 4 without model files -> FSR 3.1) is one
/// line that names every step and the AA that took over. Counted per kind (the report).
enum class From : u32 { Choice, Dlaa, Fsr4, Taa, Xess, Count };
/// `why`: the reason; `fault`: something installed or chosen does not work (else the info line). Returns the AA that takes over
Kind HandOver(From from, const Core::Vk::Context& inst, const std::string& why, bool fault);

// ---- the session (native_vkb_aa.cpp)

/// The device (null before Init)
extern const Core::Vk::Context* instance;
struct Input {
    vk::Image image{};
    vk::Format format{};
    u32 width{}, height{};
    bool depth{};
};
/// Fills `out` with what we know of one of the game's images; false: not an image of ours
bool Facts(vk::Image image, Input& out);
/// A device-wide wait
void IdleDevice(vk::Device device);
/// A view of one of the game's images for this run only: retired through the backend once the submit is done (a cache by handle went stale when the backend
/// freed an image during loading and a new one got the same handle: device lost, owner play 2026-11-16)
vk::ImageView ViewOf(VkImage image, vk::Format format, vk::ImageAspectFlags aspect);
/// Frees the AA and its images (the device is idled first)
void DestroyContext();
/// Issue 188: the launcher's render size patch (tlg_run.py: TLG_RENDER_RESOLUTION, the game's draw size; TLG_RESOLUTION_PATCH, its output size), read once as the
/// Classic Engine read them (its TemporalUpscaler constructor: an upscale session only for a render size not above the output on either side)
struct UpscaleSizes {
    u32 rw = 0, rh = 0, ow = 1920, oh = 1080;
    bool session = false;
};
[[nodiscard]] const UpscaleSizes& Sizes();
/// This frame is upscaled at the enlarge pass: an upscale session and an AA that upscales (TAA runs at the render size and the game's pass enlarges, as their
/// EngineUpscale: DLSS, XeSS or FSR only)
[[nodiscard]] bool UpscaleNow();
/// What the combine of an upscaled frame leaves for its enlarge pass (under `mutex`)
struct Pending {
    Input motion, depth;
    std::array<float, 2> jitter{};
    bool cut{}, valid{};
    std::shared_ptr<const FgCamera::Frame> camera; ///< F2b G2
    u64 value = 0; ///< the submission the combine was recorded in
    u64 queued_ns = 0; ///< when the game queued the combine (DispatchNotes::queued_ns)
};
/// The newest combine recorded in submission `value` or before it; it and the older ones are taken (those of later submissions stay)
[[nodiscard]] Pending TakePending(u64 value);
/// The AA upscales now and `p` holds a scene frame; false is counted
[[nodiscard]] bool UpscaleReady(const Pending& p);
/// A game frame the upscale could not use; true: it was the last allowed one in a row (UpMissLimit) and the upscale is off for this run from now on
[[nodiscard]] bool UpscaleMissed();
constexpr u32 UpMissLimit = 30;
/// The upscale used its frame: the count of UpscaleMissed starts again
void UpscaleWorked();
/// The AA of one frame: `frame` the colour (the HDR scene colour at the combine; issue 188: the game's finished 8-bit frame at its enlarge pass, `ldr`), `m` and
/// `d` the motion pass's motion and depth at the render size `frame.width` x `frame.height`; the result (`ow` x `oh`) goes into `dest` (the scene colour itself at
/// the combine, the enlarge pass's target). No `dest` (HDR upscale): the result stays in our output-size image (the output, or the sharpening image after an odd
/// number of RCAS passes) and `kept` gets its view. `queued_ns`: when the game queued the frame's combine (0: not known, now). False: nothing was written into `dest`
bool Record(vk::CommandBuffer cmd, const Input& frame, const Input& m, const Input& d, u32 ow, u32 oh, bool ldr, vk::Image dest, std::array<float, 2> jitter,
            bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera, u64 queued_ns, vk::ImageView* kept = nullptr);

// ---- the techniques: each records its own work for the frame `out`

enum class RunResult : u32 {
    Ran,        ///< the result is in out.output
    HandedOver, ///< this frame keeps the scene colour as drawn; another AA runs from the next one
    Failed,     ///< the AA is off for the rest of the session
};
/// TLG_VKB_DLAA_FALLBACK (native_vkb_aa_dlss.cpp)
[[nodiscard]] bool DlaaFallbackSwitch();
[[nodiscard]] Kind DlaaOrFallback(const Core::Vk::Context& inst);
RunResult RunDlaa(vk::CommandBuffer cmd, const Output::Frame& out);

[[nodiscard]] Kind XessOrHandOver(const Core::Vk::Context& inst);
RunResult RunXess(vk::CommandBuffer cmd, const Output::Frame& out);
[[nodiscard]] u64 XessRuns();

/// Makes FSR 4 for the output size; where it cannot run the hand-over has chosen the next AA
void CreateFsr4(u32 ow, u32 oh);
[[nodiscard]] bool Fsr4Made();
/// Frees FSR 3.1 and FSR 4
void DestroyFsr();
RunResult RunFsr3(vk::CommandBuffer cmd, const Output::Frame& out);
RunResult RunFsr4(vk::CommandBuffer cmd, const Output::Frame& out);
/// Counts an FSR frame: given the game's camera, or the stand-in
void CountFsrCamera(bool real);
[[nodiscard]] u64 Fsr4Runs();
[[nodiscard]] nlohmann::json FsrCameraReport();

/// TLG_VKB_TAA (native_vkb_aa_taa_smaa.cpp)
[[nodiscard]] bool TaaSwitch();
/// Makes TAA for the render size; where it cannot run the hand-over has chosen the next AA
void CreateTaa(u32 w, u32 h);
RunResult RunTaa(vk::CommandBuffer cmd, const Output::Frame& out);
[[nodiscard]] nlohmann::json SmaaReport();

// ---- the camera shift (native_vkb_aa_jitter.cpp)

/// Adds its counters to the report
void ReportJitter(nlohmann::json& report);

// ---- the HDR output (native_vkb_aa_hdr.cpp)

/// Adds its counters to the report (`upscale`: the report's part of that name)
void ReportHdr(nlohmann::json& report, nlohmann::json& upscale);

// ---- the motion in render pixels and frame generation's inputs (native_vkb_aa_fg_inputs.cpp)

/// The images and the pipeline for the motion in render pixels, and this frame's slot
[[nodiscard]] bool EnsureMotionPx(u32 w, u32 h);
/// This frame's motion in render pixels (w x h): previous - current
[[nodiscard]] Output::Image MotionPx(u32 w, u32 h);
/// The game's motion `m` (w x h) into MotionPx as DLSS and frame generation read it (vkb_aa_motion.comp)
void ConvertMotion(vk::CommandBuffer cmd, const Input& m, u32 w, u32 h);
/// Our depth images at the render size and the game's depth format (destroyed only after a device-wide wait)
[[nodiscard]] bool EnsureDepthCopies(u32 w, u32 h, vk::Format format);
/// Frees the depth copies when they have another format than `format`
void DropOtherDepthCopies(vk::Format format);
/// F2: this frame's depth (our copy) and MotionPx into the FG slot of this run for the presenter's frame generation
void FillFgSlot(vk::CommandBuffer cmd, const Input& d, u32 w, u32 h, std::array<float, 2> jitter, bool reset, std::shared_ptr<const FgCamera::Frame> fg_camera);
/// F2b: frame generation without an AA (the AA off or failed): only the FG inputs are made, at the combine
void RecordFgOnly(vk::CommandBuffer cmd, const Input& m, const Input& d, bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera);
[[nodiscard]] nlohmann::json FgReport();

} // namespace Core::Vkb::Aa
