// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_aa.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <map>

#include <nlohmann/json.hpp>
#include <vk_mem_alloc.h>

#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"
#include "common/logging/log.h"
#include "ffx_vk_portable.h"
#include "native/native_hooks.h"
#include "native/native_vkb_dlss_glue.h"
#include "native/vkb_core/vkb_reflex.h"
#include "native/native_vkb_fsr4.h"
#include "native/native_vkb_stream.h"
#include "native/native_vkb_xess_glue.h"
#include "native/native_vkb_objects.h"
#include "native/shadps4/video_core/host_shaders/vkb_aa_motion_comp.h"
#include "native/shadps4/video_core/host_shaders/vkb_rcas_comp.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "tlg_overlay.h"
#include "native/native_vkb_postfx.h" // CasSwitch: the presenter's CAS skips frames the AA step sharpened
#include "tlg_settings.h"
#include "tlg_toggles.h"
// issue 57: the normal renderer's own TAA shader (compiled from their taa.comp in this build; only read, never changed)
#include "video_core/host_shaders/taa_comp.h"

namespace {
/// a device-wide wait: every queue must be left alone meanwhile (Vulkan), so the backend's recording and upload threads wait at the queue lock, as the
/// presenter's swapchain recreate does (a wait without it lost the device, owner play 2026-11-16)
void IdleDevice(vk::Device device) {
    std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
    (void)device.waitIdle();
}
} // namespace

namespace Core::Vkb::Aa {
namespace {

enum class Kind : u32 { Off, Fsr3, Dlaa, Fsr4, Taa, Xess };

} // namespace

bool PicturePart(char part) {
    static const std::string parts = [] {
        const char* e = std::getenv("TLG_VKB_PICTURE_SETTINGS");
        const std::string v = e != nullptr ? e : "";
        // The scene texture bias is off by default, both parts: u (upscale term, log2(render / output), -0.5 at 2560 of 3840) and b (the Lab
        // tab's extra bias, default -1.00). Any negative bias on the scene pass makes the boy's hair and Trico's fur sparkle with white dots
        // while the camera orbits (s11_ColumnCorridor _050_CC_diving_01_001, hair dots per frame: -0.5 = 31, 0 = 1, +0.5 = 2.5).
        return v.empty() ? std::string("fsa") : v == "1" ? std::string("fsuba") : v == "0" ? std::string() : v;
    }();
    return parts.find(part) != std::string::npos;
}

bool Fsr4Switch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_FSR4");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

bool TaaSwitch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_TAA");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

namespace {

/// The AA in use (recording thread writes, any thread reads): decided in Init from TLG_VKB_AA; an AA that cannot run hands over to the next
/// (HandOver: DLAA to FSR 4 or FSR 3.1; FSR 4, TAA to FSR 3.1)
std::atomic<Kind> active{Kind::Off};
const char* asked = ""; ///< TLG_VKB_AA as given (report)

Kind Chosen() {
    return active.load(std::memory_order_relaxed);
}

/// The fresh-launch default's "RDNA 4 card" (owner, pull request 51: "FSR 4 on an RDNA 4 card (RX 9000)"): an AMD device in the PCI device range 0x75xx,
/// the range of the RDNA 4 chips (Navi 48: 0x7550, 0x7551; Navi 44: 0x7590); RDNA 3 is 0x74xx, RDNA 2 0x73xx. Asked once, from the device's own properties.
bool IsRdna4(const VkbVulkan::Instance& inst) {
    return inst.GetVendorID() == 0x1002 && (inst.GetDeviceID() & 0xff00u) == 0x7500u;
}

/// TLG_VKB_AA_CHOICE=0: the old way (a choice the engine has no AA for, taa or an unknown value, is AA off without a line).
bool ChoiceSwitch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_AA_CHOICE");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

/// TLG_VKB_DLAA_FALLBACK=0: the old way for DLAA (issue 99): DLAA without DLSS is FSR 3.1, an installed DLSS that cannot start or fails is AA off for the session
bool DlaaFallbackSwitch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_DLAA_FALLBACK");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

/// The hand-over (issue 99): one route for every anti-aliasing that cannot run, at the start or on any frame. Before it each case had its own (a choice the
/// engine has no AA for, issue 57; a chosen FSR 4, issue 55; a chosen TAA, issue 57) and DLAA had none (AA off for the rest of the session). The owner's
/// rules: "the game is never left without AA" (pull request 51); a DLAA that fails falls back "to FSR 4, or FSR 3.1 where FSR 4 is not available, like the
/// old engine does" (issue 99). So: DLAA -> FSR 4 on a card that runs it (the normal renderer's FSR 4 rule, IsFsr4Int8Supported), else FSR 3.1; FSR 4, TAA
/// and a choice without an AA -> FSR 3.1; FSR 3.1 itself has nothing after it (`failed`: AA off, counted). A fault (something installed or chosen that
/// does not work) is an error line and an on-screen message; the two quiet cases the owner named (DLSS not installed, FSR 4 model files not installed) are
/// an info line. The line is written once the AA that takes over is made (EnsureContext), so a chain (DLAA -> FSR 4 without model files -> FSR 3.1) is one
/// line that names every step and the AA that took over. Counted per kind (the report).
enum class From : u32 { Choice, Dlaa, Fsr4, Taa, Xess, Count };
constexpr std::array<const char*, u32(From::Count)> from_names{"the anti-aliasing choice", "DLAA", "FSR 4", "TAA", "XeSS"};
std::array<std::atomic<u64>, u32(From::Count)> c_handover_faults{}, c_handover_quiet{};
std::mutex handover_mutex;
std::array<std::string, u32(From::Count)> handover_fault, handover_quiet; ///< the last reason per kind, fault or quiet (report; under handover_mutex)
std::string handover_line;                 ///< the steps since the last AA was made (under handover_mutex)
bool handover_line_fault = false;          ///< one of them was a fault (under handover_mutex)
std::string took_over;                     ///< the AA that took over last (report; under handover_mutex)
std::atomic<bool> handover_due{false};     ///< a hand-over waits for its line (EnsureContext, or BeforeCombine when nothing could be made)

Kind HandOver(From from, const VkbVulkan::Instance& inst, const std::string& why, bool fault) {
    const u32 f = u32(from);
    (fault ? c_handover_faults : c_handover_quiet)[f].fetch_add(1, std::memory_order_relaxed);
    const Kind next = from == From::Dlaa && Fsr4Switch() && inst.IsFsr4Int8Supported() ? Kind::Fsr4 : Kind::Fsr3;
    {
        std::scoped_lock lock{handover_mutex};
        (fault ? handover_fault : handover_quiet)[f] = why;
        handover_line += handover_line.empty() ? "" : "; then ";
        handover_line += from == From::Choice ? why : fmt::format("{} could not run ({})", from_names[f], why);
        handover_line_fault = handover_line_fault || fault;
    }
    active.store(next, std::memory_order_relaxed);
    handover_due.store(true, std::memory_order_release);
    return next;
}

/// The one line of a hand-over, once the AA that took over is made (`made`: its name; `upscale`: it upscales at the game's enlarge pass, issue 188) or
/// nothing could be made (null: AA off)
void HandOverLine(const char* made, bool upscale = false) {
    if (!handover_due.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    std::scoped_lock lock{handover_mutex};
    if (handover_line.empty()) {
        return; // a second hand-over's flag, its steps already in the line written before
    }
    took_over = made != nullptr ? made : "off";
    const std::string text = handover_line + ". " + (made != nullptr ? fmt::format("{} {} took over", made, upscale ? "upscaling" : "native AA") : std::string("Nothing could take over: AA off"));
    if (handover_line_fault || made == nullptr) {
        LOG_ERROR(Render_Vulkan, "vkb aa: {}", text);
        std::string notice = text;
        notice[0] = char(std::toupper(static_cast<unsigned char>(notice[0])));
        TlgOverlay::Notice(notice, 15.0f);
    } else {
        LOG_INFO(Render_Vulkan, "vkb aa: {}", text);
    }
    handover_line.clear();
    handover_line_fault = false;
}

/// DLAA as chosen, or (DLSS installed but its bridge or NGX did not come up with our device) the fallback at the start
Kind DlaaOrFallback(const VkbVulkan::Instance& inst) {
    std::string why;
    if (!DlaaFallbackSwitch() || Core::Vkb::DlssGlue::Usable(why)) {
        return Kind::Dlaa;
    }
    return HandOver(From::Dlaa, inst, "DLSS is installed but cannot start: " + why, true);
}

/// XeSS as chosen (XessGlue: their XeSS wrapper, libxess.dll on Windows), or, where it cannot run (Linux; no library; a card or driver XeSS refuses;
/// TLG_VKB_XESS=0), the hand-over to FSR 3.1 that pull request 187 gave every choice the engine has no AA for: a fault, an error line and a notice
Kind XessOrHandOver(const VkbVulkan::Instance& inst) {
    std::string why;
    if (Core::Vkb::XessGlue::Usable(why)) {
        return Kind::Xess;
    }
    return HandOver(From::Choice, inst, "XeSS was chosen, but " + why, true);
}

/// TLG_VKB_AA: fsr3 (or 1), fsr4, dlaa, off, taa, xess, auto (the launcher on a fresh launch: the player chose nothing). The launcher passes every choice the game's
/// own settings can hold (tlg_run.backend_aa_env, the rule of TlgSettings::Load). The owner's rules (pull request 51): a choice is used as is (DLAA that
/// cannot run is FSR 4 where the card runs it, else FSR 3.1: HandOver, issue 99); the fresh-launch default is DLSS if present, else FSR 4 on an RDNA 4 card, else FSR 3.1; never without AA, so a
/// choice this engine has no AA for (an unknown value; taa with TLG_VKB_TAA=0) is a fault and FSR 3.1 runs. Not set at all (a tool that starts the engine without the
/// launcher): off, with an info line. TLG_VKB_FSR4=0: the old way for FSR 4 (fsr4 runs as FSR 3.1, auto as dlaa); TLG_VKB_AA_CHOICE=0: the old way for
/// taa and unknown values (off, no line).
Kind Resolve(const VkbVulkan::Instance& inst) {
    const char* e = std::getenv("TLG_VKB_AA");
    asked = e != nullptr ? e : "";
    const std::string v = asked;
    if (v == "fsr3" || v == "1") {
        return Kind::Fsr3;
    }
    if (v == "off" || v == "0" || v.empty()) {
        if (ChoiceSwitch()) {
            LOG_INFO(Render_Vulkan, "vkb aa: anti-aliasing off ({})", v.empty() ? "TLG_VKB_AA not set: the engine was started without the launcher"
                                                                                  : "the player's choice: Off, the game's own");
        }
        return Kind::Off;
    }
    if (v == "fsr4") {
        if (Fsr4Switch()) {
            return Kind::Fsr4;
        }
        LOG_INFO(Render_Vulkan, "vkb aa: FSR 4 asked for, TLG_VKB_FSR4=0: FSR 3.1 native AA (the old way)");
        return Kind::Fsr3;
    }
    if (v == "auto" && Fsr4Switch()) {
        if (Core::Vkb::DlssGlue::Wanted()) {
            LOG_INFO(Render_Vulkan, "vkb aa: no anti-aliasing chosen yet: DLAA (DLSS is installed)");
            return DlaaOrFallback(inst);
        }
        const bool rdna4 = IsRdna4(inst);
        LOG_INFO(Render_Vulkan, "vkb aa: no anti-aliasing chosen yet, DLSS not installed, {} (device {:04x}:{:04x}): {}", rdna4 ? "an RDNA 4 card" : "not an RDNA 4 card",
                 inst.GetVendorID(), inst.GetDeviceID(), rdna4 ? "FSR 4 native AA" : "FSR 3.1 native AA");
        return rdna4 ? Kind::Fsr4 : Kind::Fsr3;
    }
    if (v == "dlaa" || v == "auto") {
        if (Core::Vkb::DlssGlue::Wanted()) {
            return DlaaOrFallback(inst);
        }
        if (PicturePart('f')) {
            if (DlaaFallbackSwitch()) {
                return HandOver(From::Dlaa, inst, "tlg_dlss.dll / nvngx_dlss.dll are not next to the executable", false);
            }
            // the normal renderer's rule (TlgSettings::ConfigureDlssSupport): DLAA without DLSS is FSR 3.1 native AA, on every machine
            LOG_INFO(Render_Vulkan, "vkb aa: DLAA asked for, but tlg_dlss.dll / nvngx_dlss.dll are not next to the executable: FSR 3.1 native AA instead");
            return Kind::Fsr3;
        }
        LOG_WARNING(Render_Vulkan, "vkb aa: DLAA asked for, but tlg_dlss.dll / nvngx_dlss.dll are not next to the executable: AA off");
        return Kind::Off;
    }
    if (!ChoiceSwitch()) {
        return Kind::Off; // the old way
    }
    if (v == "xess") {
        return XessOrHandOver(inst);
    }
    if (v == "taa") {
        if (TaaSwitch()) {
            return Kind::Taa; // issue 57: the normal renderer's TAA (their taa.comp), native size
        }
        return HandOver(From::Choice, inst, "TAA was chosen, but the new engine has no TAA yet (TLG_VKB_TAA=0)", true); // the old way
    }
    return HandOver(From::Choice, inst, fmt::format("anti-aliasing '{}' is not a choice the new engine knows", v), true);
}

/// Live switching (owner hand test 2026-11-22: "it needs to be swappable"): TLG_VKB_AA is the AA at the start; a change of the in-game Anti-aliasing row
/// (or of tlg.ini with a settings reload) switches the AA on the next frame, with the same rules as the start (Resolve). TLG_VKB_AA_LIVE=0: the old way
/// (the start choice for the whole session). The menu is read on the game's render thread (FollowMenu, at the combine); the switch itself (resources freed
/// and the new AA made) happens on the recording thread in BeforeCombine, where every AA resource is made and used.
int menu_code = -1;                       ///< the menu's AA when last read (game's render thread)
std::atomic<int> requested_code{-1};      ///< the menu's AA to switch to
std::atomic<bool> switch_due{false};      ///< a switch waits for the recording thread
std::atomic<u64> c_switches{0};

/// The menu's AA as one code: its upscaler with "native AA" on (TlgSettings::SetUpscaler keeps dlaa = upscaler != Off), else off
int MenuCode() {
    const auto& v = TlgSettings::Get();
    return v.dlaa.load() ? v.upscaler.load() : int(TlgSettings::UpscalerOff);
}

const char* KindName(Kind k) {
    return k == Kind::Fsr3 ? "FSR 3.1" : k == Kind::Dlaa ? "DLAA" : k == Kind::Fsr4 ? "FSR 4" : k == Kind::Taa ? "TAA" : k == Kind::Xess ? "XeSS" : "off";
}

/// TLG_VKB_AA_OTHER_OFF=1: a menu choice the engine has no AA for runs without AA (the behaviour before the hand-over)
bool OtherChoiceOff() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_AA_OTHER_OFF"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// A menu choice to the engine's AA, the rules of Resolve
Kind MenuKind(int code, const VkbVulkan::Instance& inst) {
    switch (code) {
    case TlgSettings::UpscalerDlss:
        if (Core::Vkb::DlssGlue::Wanted()) {
            return DlaaOrFallback(inst);
        }
        return HandOver(From::Dlaa, inst, "tlg_dlss.dll / nvngx_dlss.dll are not next to the executable", false);
    case TlgSettings::UpscalerFsr4:
    case TlgSettings::UpscalerFsr411: // the new engine has one FSR 4
        return Fsr4Switch() ? Kind::Fsr4 : Kind::Fsr3;
    case TlgSettings::UpscalerTaa:
        return TaaSwitch() ? Kind::Taa : HandOver(From::Choice, inst, "TAA was chosen, but the new engine has no TAA yet (TLG_VKB_TAA=0)", true);
    case TlgSettings::UpscalerFsr3:
        return Kind::Fsr3;
    case TlgSettings::UpscalerOff:
        return Kind::Off;
    case TlgSettings::UpscalerXess:
        if (Core::Vkb::XessGlue::Switch() || !OtherChoiceOff()) {
            return XessOrHandOver(inst);
        }
        return Kind::Off; // TLG_VKB_XESS=0 and TLG_VKB_AA_OTHER_OFF=1: the behaviour before both
    default:
        // a choice the new engine has no AA for (a code added later) is handed over like TAA: "the game is never left without AA"
        // (pull request 51). TLG_VKB_AA_OTHER_OFF=1: such a choice runs without AA, as before.
        if (OtherChoiceOff()) {
            return Kind::Off;
        }
        const std::string name = fmt::format("anti-aliasing choice {}", code);
        return HandOver(From::Choice, inst, fmt::format("{} was chosen, but the new engine has no {} yet", name, name), true);
    }
}

const VkbVulkan::Instance* instance = nullptr;

struct Input {
    vk::Image image{};
    vk::Format format{};
    u32 width{}, height{};
    bool depth{};
};
/// The newest motion pass's attachments (recording threads, under `mutex`)
std::mutex mutex;
Input scene, motion, depth;
u64 inputs_serial = 0, used_serial = 0;
// F2b: the frame without a sky draw (see MotionImageHandle): the learned motion image and when a pass last wrote it
std::atomic<u64> motion_handle{0};
std::atomic<s64> last_motion_write_ns{0};
std::atomic<u64> c_motion_writes{0}, c_runs_without_sky{0}, c_learned_gone{0};

FfxVkPortableUpscaleContext* context = nullptr;
std::atomic<bool> sharpness_env_noted{}; ///< issue 42: TLG_VKB_AA_SHARPNESS was set while the Sharpening setting applies (noted once)
u32 ctx_w = 0, ctx_h = 0;
u32 ctx_ow = 0, ctx_oh = 0; ///< issue 188: the output size (the render size ctx_w x ctx_h when the AA runs at the combine)
bool ctx_ldr = false;       ///< issue 188: made for the game's finished (tonemapped, 8-bit) frame at its enlarge pass, not the HDR scene colour
VkImage output = VK_NULL_HANDLE;
VmaAllocation output_alloc = nullptr;
u64 frame_id = 0;
std::chrono::steady_clock::time_point last_run{};
bool failed = false;
bool fsr4_made = false;                     ///< the FSR 4 provider exists (Fsr4::Create returned Ok)
std::atomic<u64> c_fsr4_runs{0};
std::atomic<u64> c_xess_runs{0};

std::atomic<u64> c_motion_passes{0}, c_runs{0}, c_no_inputs{0}, c_unusable{0}, c_failed{0}, c_resets{0}, c_cut_resets{0};
std::atomic<u64> c_rcas_passes{0}, c_scene_bias_draws{0};
std::atomic<u64> c_smaa_drawn{0}, c_smaa_cleared_aa{0}, c_smaa_cleared_row_off{0}; ///< ClearGameSmaa's decisions

// Issue 188: the upscale result in 8-bit sRGB, and the game's finished frame copied into an sRGB image of ours (MakeUpscaleSrgb)
VkImage up_srgb = VK_NULL_HANDLE, up_in = VK_NULL_HANDLE;
VmaAllocation up_srgb_alloc = nullptr, up_in_alloc = nullptr;
// HDR interface (HdrUiTarget): the upscaled float frame the interface draws into and the HDR output pass then samples, the output-size depth/stencil
// stand-in the interface draws use, and this frame's state (recording thread). Not freed in DestroyContext: an AA switch remakes the context in the
// middle of an upscale into up_hdr (that freed it under the draw: device lost / crash when switching FSR 3.1 <-> DLSS with HDR on)
VkImage up_hdr = VK_NULL_HANDLE;
VmaAllocation up_hdr_alloc = nullptr;
vk::ImageView up_hdr_view{};
u32 up_hdr_w = 0, up_hdr_h = 0;
vk::Format up_hdr_format{};
VkImage ui_depth = VK_NULL_HANDLE;
VmaAllocation ui_depth_alloc = nullptr;
vk::ImageView ui_depth_view{};
u32 ui_depth_w = 0, ui_depth_h = 0;
vk::Format ui_depth_format{};
bool ui_active = false;      ///< this frame's interface draws into up_hdr (the frame is upscaled already)
vk::Image ui_frame{};        ///< the render-size float frame they were sent away from
std::atomic<u64> c_ui_frames{0}, c_ui_draws{0};
std::atomic<u64> c_ui_plain{0}; ///< issue 347: interface frames enlarged plainly (the AA did not upscale them)
std::array<std::atomic<u64>, 4> c_ui_plain_failed{}; ///< issue 347: plain enlargements refused (EnlargeHdrForUi: image, format, output image)
std::atomic<u64> c_ui_used{0}; ///< interface frames the HDR output pass sampled (RunUpscaleHdr); equal to hdr_ui_frames when none is left unused
std::atomic<u64> c_ui_unused{0}; ///< interface frames the HDR output pass did not sample (it ran without RunUpscaleHdr, or read another frame)
/// Issue 347: the engine's HDR output pass, one per HDR frame (HdrOutputPassRecorded). Its count marks the frame: up_hdr filled before the last one is
/// an earlier frame's (ui_epoch); its time says HDR output is on (the plain enlargement only then)
std::atomic<u64> hdr_out_passes{0};
std::atomic<bool> game_hdr{false}; ///< the game chose HDR output (sceVideoOutConfigureOutputMode BT.2020 PQ; NoteGameHdr)
std::atomic<u64> c_ui_left_small{0}; ///< HDR interface draws (HDR on, upscale session) left in the render-size frame: HdrUiDraw false at the pass
std::atomic<u64> c_ui_no_depth{0};   ///< interface draws lost: the frame was enlarged but the depth stand-in could not be made
u64 ui_epoch = 0; ///< hdr_out_passes when up_hdr was last filled for the interface
u64 ui_depth_frame = ~0ull; ///< the c_ui_frames value the stand-in was last cleared for

// Issue 42 (part s): RCAS passes after the AA, as the normal renderer's ExtraSharpen / DlssSharpen; the result ping-pongs between `output` and this image
VkImage sharpen_img = VK_NULL_HANDLE;
VmaAllocation sharpen_alloc = nullptr;
vk::ImageView sharpen_view{};
vk::DescriptorSetLayout rcas_set_layout{};
vk::PipelineLayout rcas_layout{};
vk::Pipeline rcas_pipeline{};
bool rcas_broken = false; ///< the pipeline could not be made (logged once, in the report): the AA's own sharpening only
std::atomic<bool> frame_cut{false}; ///< K4: the engine's camera-cut flag of the frame being recorded (render thread)

// Issue 57: TAA, the normal renderer's (their TemporalUpscaler::RecordTaa with taa.comp): two histories (scene colour and depth, RGBA32F) alternate
// between read and write; its result goes to `output`, its sharpening is the RCAS passes after it (as DLAA: an AA without RCAS of its own)
std::array<VkImage, 2> taa_hist{};
std::array<VmaAllocation, 2> taa_hist_allocs{};
std::array<vk::ImageView, 2> taa_hist_views{};
u32 taa_next = 0; ///< the history written this frame (the other one is read)
vk::DescriptorSetLayout taa_set_layout{};
vk::PipelineLayout taa_layout{};
vk::Pipeline taa_pipeline{};
vk::Sampler taa_sampler{};
std::atomic<u64> c_taa_runs{0};

bool Facts(vk::Image image, Input& out) {
    out.image = image;
    return image && Core::Vkb::ImageFacts(image, out.format, out.width, out.height, out.depth);
}

vk::ImageUsageFlags UsageOf(const Input& in) {
    // the rule our images are made with (native_vkb_objects.cpp): transfer and sampled, plus the attachment use these targets have
    return vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled |
           (in.depth ? vk::ImageUsageFlagBits::eDepthStencilAttachment : vk::ImageUsageFlagBits::eColorAttachment);
}

FfxVkPortableImage Describe(VkImage image, VkFormat format, u32 w, u32 h, VkImageUsageFlags usage, VkImageAspectFlags aspect, FfxVkPortableResourceState state) {
    FfxVkPortableImage out{};
    out.structSize = sizeof(out);
    out.image = image;
    out.format = format;
    out.extent = {w, h};
    out.mipCount = 1;
    out.arrayLayers = 1;
    out.usage = usage;
    out.aspect = aspect;
    out.state = state;
    return out;
}

// F1d (DLAA): the motion in pixels (vkb_aa_motion.comp), views of the inputs (by image), the conversion pipeline
/// F2: the motion and depth copies rotate over this many frames, each published with the timeline value of its command buffer; the presenter takes the newest whose
/// value the GPU has passed (the frame being flipped; the recorder may already record the next ones into other slots). Upstream records frame generation on the frame's
/// own scheduler; ours is the presenter's, so this stands in for that order.
constexpr u32 FgSlots = 4;
std::array<VkImage, FgSlots> motion_pxs{};
std::array<VmaAllocation, FgSlots> motion_px_allocs{};
std::array<vk::ImageView, FgSlots> motion_px_views{};
u32 px_index = 0; ///< the slot of this run
VkImage motion_px = VK_NULL_HANDLE;
vk::ImageView motion_px_view{}, output_view{};
// F2: the newest frame's inputs for frame generation
std::mutex fg_mutex;
struct FgSlot {
    FgInputs inputs{};
    u64 value = 0;  ///< the stream timeline value the slot's commands go out with
    u64 serial = 0; ///< 0: empty
};
std::array<FgSlot, FgSlots> fg_slots{};
u64 fg_serial = 0, fg_taken = 0;
// F2: our copy of the scene depth (double-buffered with the motion): the presenter reads only images the AA owns, the backend frees the game's (loading)
std::array<VkImage, FgSlots> depth_copies{};
std::array<VmaAllocation, FgSlots> depth_copy_allocs{};
std::array<vk::ImageView, FgSlots> depth_copy_views{};
vk::Format depth_copy_format{};
u32 depth_copy_w = 0, depth_copy_h = 0;
// F2b G3: the finished frame before its interface: the game's final quad target (RenderScene S25, PS f5fe28e2) copied right after the quad, before the
// interface draws over it (S26-S28); one copy per slot. Recording thread only (hudless_due: the newest slot waits for its quad).
std::array<VkImage, FgSlots> hudless_copies{};
std::array<VmaAllocation, FgSlots> hudless_allocs{};
std::array<vk::ImageView, FgSlots> hudless_views{};
vk::Format hudless_format{};
u32 hudless_w = 0, hudless_h = 0;
bool hudless_due = false;
bool fg_only_failed = false;              ///< F2b: frame generation without an AA could not make its images (recording thread)
std::atomic<u64> c_fg_only_runs{0};       ///< F2b: frames whose FG inputs were made without an AA
std::atomic<u64> c_fg_take_matched{0};    ///< F2b: FG inputs taken from the frame whose display buffer is shown
std::atomic<u64> c_fsr_camera_real{0};    ///< FSR 3.1 / FSR 4 frames given the game's camera
std::atomic<u64> c_fsr_camera_standin{0}; ///< FSR 3.1 / FSR 4 frames given the stand-in camera (none read)
std::atomic<u64> c_fg_take_finished{0};   ///< F2b: FG inputs taken as the newest finished frame (no frame matched the shown buffer)
std::atomic<u64> c_hudless_copies{0}, c_hudless_failed{0}, c_hudless_used{0}, c_hudless_other_buffer{0}, c_hudless_not_made{0};
vk::DescriptorSetLayout motion_set_layout{};
vk::PipelineLayout motion_layout{};
vk::Pipeline motion_pipeline{};
u32 dl_w = 0, dl_h = 0;

/// A view of one of the game's images for this run only: retired through the backend once the submit is done (a cache by handle went stale when the backend
/// freed an image during loading and a new one got the same handle: device lost, owner play 2026-11-16)
vk::ImageView ViewOf(VkImage image, vk::Format format, vk::ImageAspectFlags aspect) {
    const auto [r, view] = instance->GetDevice().createImageView(
        {.image = vk::Image{image}, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = {aspect, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        return {};
    }
    Core::Vkb::RetireView(view);
    return view;
}

// FSR 4: our copies of the scene colour and depth. The provider registers at most 8 images, by view, and never forgets one (MAX_EXTERNAL_IMAGES in
// ffx_vk_fsr4_v07.c); the game's images get a new view every run here (ViewOf), so it is handed views that stay: these two, the motion slots, the output
VkImage f4_color = VK_NULL_HANDLE, f4_depth = VK_NULL_HANDLE;
VmaAllocation f4_color_alloc = nullptr, f4_depth_alloc = nullptr;
vk::ImageView f4_color_view{}, f4_depth_view{};
vk::Format f4_color_format{}, f4_depth_format{};
u32 f4_w = 0, f4_h = 0;

/// The device is idle (DestroyContext, or a format change below)
void DestroyFsr4Inputs() {
    const vk::Device device = instance->GetDevice();
    if (f4_color != VK_NULL_HANDLE) {
        device.destroyImageView(f4_color_view);
        vmaDestroyImage(instance->GetAllocator(), f4_color, f4_color_alloc);
        f4_color = VK_NULL_HANDLE, f4_color_alloc = nullptr, f4_color_view = vk::ImageView{};
    }
    if (f4_depth != VK_NULL_HANDLE) {
        device.destroyImageView(f4_depth_view);
        vmaDestroyImage(instance->GetAllocator(), f4_depth, f4_depth_alloc);
        f4_depth = VK_NULL_HANDLE, f4_depth_alloc = nullptr, f4_depth_view = vk::ImageView{};
    }
}

bool MakeCopyImage(u32 w, u32 h, vk::Format format, vk::ImageAspectFlags aspect, VkImage& image, VmaAllocation& alloc, vk::ImageView& view) {
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc_info, &image, &alloc, nullptr) != VK_SUCCESS) {
        image = VK_NULL_HANDLE, alloc = nullptr;
        return false;
    }
    const auto [r, v] = instance->GetDevice().createImageView(
        {.image = vk::Image{image}, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = {aspect, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        vmaDestroyImage(instance->GetAllocator(), image, alloc);
        image = VK_NULL_HANDLE, alloc = nullptr;
        return false;
    }
    view = v;
    return true;
}

bool EnsureFsr4Inputs(u32 w, u32 h, vk::Format color_format, vk::Format depth_format) {
    if (f4_color != VK_NULL_HANDLE && f4_depth != VK_NULL_HANDLE && f4_w == w && f4_h == h && f4_color_format == color_format && f4_depth_format == depth_format) {
        return true;
    }
    if (f4_color != VK_NULL_HANDLE || f4_depth != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice()); // earlier frames may still read them
        DestroyFsr4Inputs();
    }
    if (!MakeCopyImage(w, h, color_format, vk::ImageAspectFlagBits::eColor, f4_color, f4_color_alloc, f4_color_view) ||
        !MakeCopyImage(w, h, depth_format, vk::ImageAspectFlagBits::eDepth, f4_depth, f4_depth_alloc, f4_depth_view)) {
        DestroyFsr4Inputs();
        return false;
    }
    f4_w = w, f4_h = h, f4_color_format = color_format, f4_depth_format = depth_format;
    return true;
}

void DestroyDepthCopies() {
    {
        std::scoped_lock fg_lock{fg_mutex};
        fg_slots = {};
    }
    for (u32 i = 0; i < FgSlots; ++i) {
        if (depth_copies[i] != VK_NULL_HANDLE) {
            instance->GetDevice().destroyImageView(depth_copy_views[i]);
            vmaDestroyImage(instance->GetAllocator(), depth_copies[i], depth_copy_allocs[i]);
            depth_copies[i] = VK_NULL_HANDLE;
        }
        if (hudless_copies[i] != VK_NULL_HANDLE) {
            instance->GetDevice().destroyImageView(hudless_views[i]);
            vmaDestroyImage(instance->GetAllocator(), hudless_copies[i], hudless_allocs[i]);
            hudless_copies[i] = VK_NULL_HANDLE;
        }
    }
    hudless_w = hudless_h = 0;
    hudless_due = false;
}

/// F2b G3: our copies of the final quad's target (its size and format; mutable so the presenter can read an 8-bit one through its sRGB twin)
bool EnsureHudless(u32 w, u32 h, vk::Format format) {
    if (hudless_copies[0] != VK_NULL_HANDLE && hudless_format == format && hudless_w == w && hudless_h == h) {
        return true;
    }
    if (hudless_copies[0] != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice()); // the presenter may still read the old copies
        {
            std::scoped_lock fg_lock{fg_mutex};
            for (FgSlot& slot : fg_slots) {
                slot.inputs.hudless = vk::Image{}, slot.inputs.hudless_view = vk::ImageView{};
            }
        }
        for (u32 i = 0; i < FgSlots; ++i) {
            instance->GetDevice().destroyImageView(hudless_views[i]);
            vmaDestroyImage(instance->GetAllocator(), hudless_copies[i], hudless_allocs[i]);
            hudless_copies[i] = VK_NULL_HANDLE;
        }
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < FgSlots; ++i) {
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &hudless_copies[i], &hudless_allocs[i], nullptr) != VK_SUCCESS) {
            hudless_copies[i] = VK_NULL_HANDLE;
            for (u32 k = 0; k < i; ++k) {
                instance->GetDevice().destroyImageView(hudless_views[k]);
                vmaDestroyImage(instance->GetAllocator(), hudless_copies[k], hudless_allocs[k]);
                hudless_copies[k] = VK_NULL_HANDLE;
            }
            return false;
        }
        hudless_views[i] = instance->GetDevice().createImageView({.image = vk::Image{hudless_copies[i]}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                  .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    }
    hudless_format = format, hudless_w = w, hudless_h = h;
    return true;
}

/// F2: our depth images at the render size and the game's depth format (destroyed only after a device-wide wait)
bool EnsureDepthCopies(u32 w, u32 h, vk::Format format) {
    if (depth_copies[0] != VK_NULL_HANDLE && depth_copy_format == format && depth_copy_w == w && depth_copy_h == h) {
        return true;
    }
    DestroyDepthCopies(); // EnsureDlaa has idled the device on a size change; a format change idles here
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, // source: FSR's depth copy
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < FgSlots; ++i) {
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &depth_copies[i], &depth_copy_allocs[i], nullptr) != VK_SUCCESS) {
            return false;
        }
        depth_copy_views[i] = instance->GetDevice().createImageView({.image = vk::Image{depth_copies[i]}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                     .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}}).value;
    }
    depth_copy_format = format, depth_copy_w = w, depth_copy_h = h;
    return true;
}

bool EnsureDlaa(u32 w, u32 h) {
    const vk::Device device = instance->GetDevice();
    if (!motion_pipeline) {
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        motion_set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                              .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 8};
        motion_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &motion_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
        const std::span<const u32> code{VKB_AA_MOTION_COMP};
        const vk::ShaderModule module = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()}).value;
        const auto [r, pipeline] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = motion_layout});
        device.destroyShaderModule(module);
        if (r != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "vkb aa: motion pipeline failed");
            return false;
        }
        motion_pipeline = pipeline;
    }
    if (motion_pxs[0] != VK_NULL_HANDLE && dl_w == w && dl_h == h) {
        px_index = (px_index + 1) % FgSlots;
        motion_px = motion_pxs[px_index], motion_px_view = motion_px_views[px_index];
        return true;
    }
    if (motion_pxs[0] != VK_NULL_HANDLE) {
        IdleDevice(device);
        for (u32 i = 0; i < FgSlots; ++i) {
            device.destroyImageView(motion_px_views[i]);
            vmaDestroyImage(instance->GetAllocator(), motion_pxs[i], motion_px_allocs[i]);
            motion_pxs[i] = VK_NULL_HANDLE;
        }
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R16G16_SFLOAT,
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < FgSlots; ++i) {
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &motion_pxs[i], &motion_px_allocs[i], nullptr) != VK_SUCCESS) {
            return false;
        }
        motion_px_views[i] = device.createImageView({.image = vk::Image{motion_pxs[i]}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR16G16Sfloat,
                                                     .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    }
    px_index = 0;
    motion_px = motion_pxs[0], motion_px_view = motion_px_views[0];
    {
        std::scoped_lock fg_lock{fg_mutex};
        fg_slots = {};
    }
    dl_w = w, dl_h = h;
    return true;
}

void DestroyContext() {
    // every image below may still be in use by frames already sent (the output and TAA's histories too: second read of issue 57)
    if (context != nullptr || fsr4_made || output != VK_NULL_HANDLE || taa_hist[0] != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice());
    }
    if (context != nullptr) {
        ffxVkPortableUpscaleContextDestroy(context);
        context = nullptr;
    }
    if (fsr4_made) {
        Core::Vkb::Fsr4::Destroy();
        fsr4_made = false;
    }
    DestroyFsr4Inputs();
    for (u32 i = 0; i < taa_hist.size(); ++i) {
        if (taa_hist[i] != VK_NULL_HANDLE) {
            instance->GetDevice().destroyImageView(taa_hist_views[i]);
            vmaDestroyImage(instance->GetAllocator(), taa_hist[i], taa_hist_allocs[i]);
            taa_hist[i] = VK_NULL_HANDLE, taa_hist_allocs[i] = nullptr, taa_hist_views[i] = vk::ImageView{};
        }
    }
    if (output != VK_NULL_HANDLE) {
        if (output_view) {
            instance->GetDevice().destroyImageView(output_view);
            output_view = vk::ImageView{};
        }
        vmaDestroyImage(instance->GetAllocator(), output, output_alloc);
        output = VK_NULL_HANDLE, output_alloc = nullptr;
    }
    if (sharpen_img != VK_NULL_HANDLE) {
        instance->GetDevice().destroyImageView(sharpen_view);
        sharpen_view = vk::ImageView{};
        vmaDestroyImage(instance->GetAllocator(), sharpen_img, sharpen_alloc);
        sharpen_img = VK_NULL_HANDLE, sharpen_alloc = nullptr;
    }
    if (up_srgb != VK_NULL_HANDLE) {
        vmaDestroyImage(instance->GetAllocator(), up_srgb, up_srgb_alloc);
        up_srgb = VK_NULL_HANDLE, up_srgb_alloc = nullptr;
    }
    if (up_in != VK_NULL_HANDLE) {
        vmaDestroyImage(instance->GetAllocator(), up_in, up_in_alloc);
        up_in = VK_NULL_HANDLE, up_in_alloc = nullptr;
    }
    // up_hdr and ui_depth stay (see their declaration): EnsureUpscaleHdr / EnsureUiDepth remake them when the size or format changes
}

/// The HDR interface's float image (`ow` x `oh`, the game's float frame format): the AA's result is blitted in, the interface draws into it, the HDR output
/// pass samples it
bool EnsureUpscaleHdr(u32 ow, u32 oh, vk::Format format) {
    if (up_hdr != VK_NULL_HANDLE && up_hdr_w == ow && up_hdr_h == oh && up_hdr_format == format) {
        return true;
    }
    if (up_hdr != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice()); // frames already sent may still sample the old one
        instance->GetDevice().destroyImageView(up_hdr_view);
        up_hdr_view = vk::ImageView{};
        vmaDestroyImage(instance->GetAllocator(), up_hdr, up_hdr_alloc);
        up_hdr = VK_NULL_HANDLE, up_hdr_alloc = nullptr, up_hdr_w = 0, up_hdr_h = 0;
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {ow, oh, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &up_hdr, &up_hdr_alloc, nullptr) != VK_SUCCESS) {
        up_hdr = VK_NULL_HANDLE, up_hdr_alloc = nullptr;
        return false;
    }
    const auto [r, view] = instance->GetDevice().createImageView({.image = vk::Image{up_hdr}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                   .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        vmaDestroyImage(instance->GetAllocator(), up_hdr, up_hdr_alloc);
        up_hdr = VK_NULL_HANDLE, up_hdr_alloc = nullptr;
        return false;
    }
    up_hdr_view = view, up_hdr_w = ow, up_hdr_h = oh, up_hdr_format = format;
    return true;
}

bool HasStencil(vk::Format f) {
    return f == vk::Format::eD32SfloatS8Uint || f == vk::Format::eD24UnormS8Uint || f == vk::Format::eD16UnormS8Uint || f == vk::Format::eS8Uint;
}

/// The HDR interface's depth/stencil stand-in (`ow` x `oh`, the game's depth format): the interface draws keep their depth/stencil attachment at the output size
bool EnsureUiDepth(u32 ow, u32 oh, vk::Format format) {
    if (ui_depth != VK_NULL_HANDLE && ui_depth_w == ow && ui_depth_h == oh && ui_depth_format == format) {
        return true;
    }
    if (ui_depth != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice());
        instance->GetDevice().destroyImageView(ui_depth_view);
        ui_depth_view = vk::ImageView{};
        vmaDestroyImage(instance->GetAllocator(), ui_depth, ui_depth_alloc);
        ui_depth = VK_NULL_HANDLE, ui_depth_alloc = nullptr, ui_depth_w = 0, ui_depth_h = 0;
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {ow, oh, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &ui_depth, &ui_depth_alloc, nullptr) != VK_SUCCESS) {
        ui_depth = VK_NULL_HANDLE, ui_depth_alloc = nullptr;
        return false;
    }
    const vk::ImageAspectFlags aspect = HasStencil(format) ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
    const auto [r, view] = instance->GetDevice().createImageView({.image = vk::Image{ui_depth}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                   .subresourceRange = {aspect, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        vmaDestroyImage(instance->GetAllocator(), ui_depth, ui_depth_alloc);
        ui_depth = VK_NULL_HANDLE, ui_depth_alloc = nullptr;
        return false;
    }
    ui_depth_view = view, ui_depth_w = ow, ui_depth_h = oh, ui_depth_format = format, ui_depth_frame = ~0ull;
    return true;
}

/// Issue 195: the DLSS upscale reads the finished frame in linear light (MakeUpscaleSrgb), so it gets the HDR flag: without it DLSS takes the input as gamma
/// encoded (NVIDIA's DLSS guide), and the boy left a black trail in dark fog (s10_Pit). TLG_VKB_DLSS_LINEAR_INPUT=0: the old way, without the flag
bool DlssLinearInput() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_DLSS_LINEAR_INPUT"); return e == nullptr || e[0] != '0'; }();
    return on;
}

/// Issue 188: the upscale's images in the game's 8-bit encoding. Input (`w` x `h`): the game's finished frame copied bit for bit into an sRGB image, so the AA
/// reads it in linear light (their RunGameUpscale reads it through an sRGB view; a copy needs no other-format view of the game's image, which a target made
/// without MUTABLE_FORMAT, TLG_VKB_TARGETS_FIXED=1, does not allow). Result (`ow` x `oh`): the AA's linear output blitted in (the encoding, once, as their
/// blit into the sRGB target), then copied bit for bit into the enlarge pass's target (any 8-bit RGBA format of the same size)
bool MakeUpscaleSrgb(u32 w, u32 h, u32 ow, u32 oh) {
    const VmaAllocationCreateInfo in_alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    const VkImageCreateInfo in_ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                  .imageType = VK_IMAGE_TYPE_2D,
                                  .format = VK_FORMAT_R8G8B8A8_SRGB,
                                  .extent = {w, h, 1},
                                  .mipLevels = 1,
                                  .arrayLayers = 1,
                                  .samples = VK_SAMPLE_COUNT_1_BIT,
                                  .tiling = VK_IMAGE_TILING_OPTIMAL,
                                  .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                  .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                  .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    if (vmaCreateImage(instance->GetAllocator(), &in_ci, &in_alloc, &up_in, &up_in_alloc, nullptr) != VK_SUCCESS) {
        up_in = VK_NULL_HANDLE, up_in_alloc = nullptr;
        return false;
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R8G8B8A8_SRGB,
                               .extent = {ow, oh, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &up_srgb, &up_srgb_alloc, nullptr) != VK_SUCCESS) {
        up_srgb = VK_NULL_HANDLE, up_srgb_alloc = nullptr;
        return false;
    }
    return true;
}

/// A chosen FSR 4 or TAA that cannot run: a fault, said in the log and on screen (owner, pull request 51: no quiet switch); FSR 3.1 native AA takes over
/// (HandOver) so the game keeps its anti-aliasing
void Fsr4Fault(const std::string& why) {
    HandOver(From::Fsr4, *instance, why, true);
}
void TaaFault(const std::string& why) {
    HandOver(From::Taa, *instance, why, true);
}

/// TAA's pipeline (once; their layout: 4 sampled inputs with a nearest sampler, 3 storage outputs, 64 bytes of push constants) and its two histories at
/// this size (made after DestroyContext, so the first frame is a reset). False: `why` says what failed.
bool EnsureTaa(u32 w, u32 h, std::string& why) {
    const vk::Device device = instance->GetDevice();
    if (!taa_pipeline) {
        std::array<vk::DescriptorSetLayoutBinding, 7> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i, .descriptorType = i < 4 ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage,
                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        // each part made once; one that failed is tried again on the next call (null)
        if (!taa_set_layout) {
            taa_set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                               .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
        }
        if (taa_set_layout && !taa_layout) {
            const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 64};
            taa_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &taa_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
        }
        if (!taa_sampler) {
            taa_sampler = device.createSampler({.magFilter = vk::Filter::eNearest, .minFilter = vk::Filter::eNearest, .mipmapMode = vk::SamplerMipmapMode::eNearest,
                                                .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                                                .addressModeW = vk::SamplerAddressMode::eClampToEdge}).value;
        }
        if (!taa_set_layout || !taa_layout || !taa_sampler) {
            why = "its pipeline layout could not be made";
            return false;
        }
        const std::span<const u32> code{TAA_COMP};
        const auto [mr, module] = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()});
        if (mr != vk::Result::eSuccess) {
            why = "its shader could not be loaded";
            return false;
        }
        const auto [r, pipeline] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = taa_layout});
        device.destroyShaderModule(module);
        if (r != vk::Result::eSuccess) {
            why = "its pipeline could not be made";
            return false;
        }
        taa_pipeline = pipeline;
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R32G32B32A32_SFLOAT,
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < taa_hist.size(); ++i) {
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &taa_hist[i], &taa_hist_allocs[i], nullptr) != VK_SUCCESS) {
            taa_hist[i] = VK_NULL_HANDLE, taa_hist_allocs[i] = nullptr;
            why = "its history images could not be made";
            return false;
        }
        const auto [vr, view] = device.createImageView({.image = vk::Image{taa_hist[i]}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR32G32B32A32Sfloat,
                                                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
        if (vr != vk::Result::eSuccess) {
            why = "its history views could not be made";
            return false; // the caller's DestroyContext frees the images made so far
        }
        taa_hist_views[i] = view;
    }
    taa_next = 0;
    return true;
}

const char* AaName() {
    return Chosen() == Kind::Fsr4 ? "FSR 4" : Chosen() == Kind::Taa ? "TAA" : Chosen() == Kind::Dlaa ? "DLAA" : Chosen() == Kind::Xess ? "XeSS" : "FSR 3.1";
}

/// DLAA and XeSS: a library outside the engine runs the AA (DlssGlue, XessGlue), the engine makes only the output image and the motion in render pixels
bool LibraryAa() {
    return Chosen() == Kind::Dlaa || Chosen() == Kind::Xess;
}

/// `w` x `h`: the render size; `ow` x `oh`: the output size (the same at the combine); `ldr`: the input is the game's finished 8-bit frame (issue 188 upscale)
bool EnsureContext(u32 w, u32 h, u32 ow, u32 oh, bool ldr) {
    if ((context != nullptr || (LibraryAa() && output != VK_NULL_HANDLE) || (Chosen() == Kind::Fsr4 && fsr4_made) ||
         (Chosen() == Kind::Taa && taa_hist[0] != VK_NULL_HANDLE)) && ctx_w == w && ctx_h == h && ctx_ow == ow && ctx_oh == oh && ctx_ldr == ldr) {
        HandOverLine(AaName(), ldr); // a hand-over to an AA that already exists (none today) still gets its line
        return true;
    }
    DestroyContext();
    if (Chosen() == Kind::Fsr4) {
        // their Fsr4Upscaler::CreateBackend for the engine upscale: the model of the applied preset (native under the resolution patch, their RenderPreset) for
        // the output size, render and upscale sizes up to the output size
        const auto start = Core::Vkb::Fsr4::Create(*instance, ow, oh);
        if (start == Core::Vkb::Fsr4::Start::Ok) {
            fsr4_made = true;
        } else if (start == Core::Vkb::Fsr4::Start::NoModel) {
            // the owner's one exception: the FSR 4 files are not installed, FSR 3.1 instead with an info line, nothing on screen
            HandOver(From::Fsr4, *instance, "its model files are not installed: " + Core::Vkb::Fsr4::Problem(), false);
        } else {
            Fsr4Fault(Core::Vkb::Fsr4::Problem());
        }
    }
    if (Chosen() == Kind::Taa) {
        std::string why;
        if (!EnsureTaa(w, h, why)) {
            DestroyContext(); // a history made before the failure
            TaaFault(why);
        }
    }
    if (LibraryAa() || Chosen() == Kind::Fsr4 || Chosen() == Kind::Taa) {
        goto make_output; // DLAA (DlssGlue), XeSS (XessGlue), FSR 4 (native_vkb_fsr4) and TAA (above) have their own; only the output image is shared
    }
    {
    FfxVkPortableDeviceInfo device_info{};
    device_info.structSize = sizeof(device_info);
    device_info.instance = instance->GetInstance();
    device_info.physicalDevice = instance->GetPhysicalDevice();
    device_info.device = instance->GetDevice();
    device_info.getDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    device_info.queue = instance->GetGraphicsQueue();
    device_info.queueFamilyIndex = instance->GetGraphicsQueueFamilyIndex();
    device_info.shaderFloat16Enabled = instance->IsShaderFloat16Supported() ? VK_TRUE : VK_FALSE;
    device_info.subgroupSizeControlEnabled = VK_TRUE;
    device_info.synchronization2Enabled = VK_TRUE;
    device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE;
    FfxVkPortableUpscaleCreateInfo create_info{};
    create_info.structSize = sizeof(create_info);
    // native AA runs on the HDR scene colour; the upscale on the game's tonemapped frame (their EnsureResources: no flags then)
    create_info.flags = ldr ? 0u : (FFX_VK_PORTABLE_CONTEXT_HDR_COLOR_INPUT | FFX_VK_PORTABLE_CONTEXT_AUTO_EXPOSURE);
    create_info.maxRenderSize = {w, h};
    create_info.maxOutputSize = {ow, oh};
    if (const u64 issues = ffxVkPortableValidateUpscaleCreateInfo(&create_info); issues != 0) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 create info rejected ({:#x})", issues);
        return false;
    }
    if (ffxVkPortableUpscaleContextCreate(&device_info, &create_info, &context) != FFX_VK_PORTABLE_OK) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 context creation failed");
        context = nullptr;
        return false;
    }
    }
make_output:
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                               .extent = {ow, oh, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &output, &output_alloc, nullptr) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "vkb aa: output image failed");
        if (context != nullptr) {
            ffxVkPortableUpscaleContextDestroy(context);
            context = nullptr;
        }
        return false;
    }
    output_view = instance->GetDevice().createImageView({.image = vk::Image{output}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR16G16B16A16Sfloat,
                                                         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    if (PicturePart('s')) { // issue 42: the second image of the RCAS passes (same format and use as the output)
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &sharpen_img, &sharpen_alloc, nullptr) != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "vkb aa: sharpening image failed");
            sharpen_img = VK_NULL_HANDLE, sharpen_alloc = nullptr;
            DestroyContext();
            return false;
        }
        sharpen_view = instance->GetDevice().createImageView({.image = vk::Image{sharpen_img}, .viewType = vk::ImageViewType::e2D,
                                                              .format = vk::Format::eR16G16B16A16Sfloat,
                                                              .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    }
    if (ldr && !MakeUpscaleSrgb(w, h, ow, oh)) {
        LOG_ERROR(Render_Vulkan, "vkb aa: upscale result image failed");
        DestroyContext();
        return false;
    }
    ctx_w = w, ctx_h = h, ctx_ow = ow, ctx_oh = oh, ctx_ldr = ldr;
    frame_id = 0;
    if (ldr) {
        LOG_INFO(Render_Vulkan, "vkb aa: {} upscale {}x{} -> {}x{} on the game's motion vectors, in place of the game's enlarge pass", AaName(), w, h, ow, oh);
    } else if (ow != w || oh != h) {
        LOG_INFO(Render_Vulkan, "vkb aa: {} upscale {}x{} -> {}x{} of the HDR scene result, for the engine's HDR output pass", AaName(), w, h, ow, oh);
    } else if (Chosen() == Kind::Fsr3) {
        LOG_INFO(Render_Vulkan, "vkb aa: FSR 3.1 native AA {}x{} on the game's motion vectors", w, h);
    } else if (Chosen() == Kind::Fsr4) {
        LOG_INFO(Render_Vulkan, "vkb aa: FSR 4 native AA {}x{} on the game's motion vectors (in render pixels)", w, h);
    } else if (Chosen() == Kind::Taa) {
        LOG_INFO(Render_Vulkan, "vkb aa: TAA {}x{} on the game's motion vectors (in render pixels)", w, h);
    }
    HandOverLine(AaName(), ldr);
    return true;
}

void Barrier(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                               .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
}

bool EnsureRcas() {
    if (rcas_pipeline || rcas_broken) {
        return !rcas_broken;
    }
    rcas_broken = true; // until made
    const vk::Device device = instance->GetDevice();
    const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
        {.binding = 0, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 1, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    rcas_set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                        .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 8};
    rcas_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &rcas_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
    const std::span<const u32> code{VKB_RCAS_COMP};
    const vk::ShaderModule module = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()}).value;
    const auto [r, pipeline] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = rcas_layout});
    device.destroyShaderModule(module);
    if (r != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "vkb aa: sharpening pipeline failed");
        return false;
    }
    rcas_pipeline = pipeline;
    rcas_broken = false;
    return true;
}

/// One RCAS pass (vkb_rcas.comp) from `src` into `dst`, both RGBA16F in GENERAL
void RcasPass(vk::CommandBuffer cmd, vk::ImageView src, vk::ImageView dst, u32 w, u32 h, float strength) {
    const vk::DescriptorImageInfo src_info{.imageView = src, .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo dst_info{.imageView = dst, .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &src_info},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &dst_info},
    }};
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, rcas_pipeline);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, rcas_layout, 0, writes);
    const std::array<float, 2> params{strength, 1.0f};
    cmd.pushConstants(rcas_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params), params.data());
    cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
    Barrier(cmd);
    c_rcas_passes.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

void Init(const VkbVulkan::Instance& instance_) {
    instance = &instance_;
    active.store(Resolve(instance_), std::memory_order_relaxed);
    if (Core::Vkb::DlssGlue::LiveAaSwitch()) {
        // the in-game menu greys out what the card cannot run; the normal renderer sets these (their vk_temporal_upscaler.cpp), the new engine did not, so
        // DLAA and FSR 4 were greyed out in its menu. One FSR 4 here: both FSR 4 rows run it.
        const bool fsr4 = Fsr4Switch() && instance_.IsFsr4Int8Supported();
        TlgSettings::ConfigureUpscalerSupport(fsr4, fsr4);
        std::string why;
        const bool dlss = Core::Vkb::DlssGlue::Usable(why);
        TlgSettings::ConfigureDlssSupport(dlss, dlss ? nullptr : why.c_str());
        if (Core::Vkb::DlssGlue::LiveFgSwitch()) {
            TlgSettings::ConfigureDlssFgSupport(dlss && Core::Vkb::DlssGlue::FgSupported()); // F2b G5: the menu's DLSS frame generation, as theirs sets it
        }
        menu_code = MenuCode(); // the start value is not a switch
        if (asked[0] == '\0') {
            // TLG_VKB_AA not set (started without the launcher): the menu shows the tlg.ini choice, so run that choice, else the menu says
            // DLAA while the engine runs off until the row is changed by hand
            active.store(MenuKind(menu_code, instance_), std::memory_order_relaxed);
            LOG_INFO(Render_Vulkan, "vkb aa: TLG_VKB_AA not set: the in-game menu's choice ({}) runs", KindName(active.load()));
        }
#ifdef _WIN32
        // XeSS (Windows): the menu greys XeSS out from this check and tlg.ini keeps it for the launcher (xess_supported), as the normal renderer does
        // (their vk_temporal_upscaler.cpp). After the start choice: where XeSS cannot run, their rule turns the menu's XeSS into FSR 3.1, so the start
        // choice above has made its hand-over line and notice first. Linux (no XeSS) and TLG_VKB_XESS=0: not called, as before
        if (Core::Vkb::XessGlue::Switch()) {
            std::string xess_why;
            const bool xess = Core::Vkb::XessGlue::Usable(xess_why);
            TlgSettings::ConfigureXessSupport(xess, xess ? nullptr : xess_why.c_str());
            menu_code = MenuCode(); // their fallback may have changed the menu's choice: still the start value, not a switch
        }
#endif
    }
}

void FollowMenu() {
    if (!Core::Vkb::DlssGlue::LiveAaSwitch() || instance == nullptr) {
        return;
    }
    const int code = MenuCode();
    if (code == menu_code) {
        return;
    }
    menu_code = code;
    requested_code.store(code, std::memory_order_relaxed);
    switch_due.store(true, std::memory_order_release);
}

bool SwitchDue() {
    return switch_due.load(std::memory_order_acquire);
}

bool On() {
    return Chosen() != Kind::Off;
}

bool Running();

bool JitterWanted() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_AA_JITTER"); return e == nullptr || e[0] != '0'; }();
    return on;
}

bool MeshKeySwitch() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_AA_MESH_KEY"); return e == nullptr || e[0] != '0'; }();
    return on;
}

namespace {
/// Issue 188: the launcher's render size patch (tlg_run.py: TLG_RENDER_RESOLUTION, the game's draw size; TLG_RESOLUTION_PATCH, its output size), read once as the
/// normal renderer reads them (their TemporalUpscaler constructor: an upscale session only for a render size not above the output on either side)
struct UpscaleSizes {
    u32 rw = 0, rh = 0, ow = 1920, oh = 1080;
    bool session = false;
};
bool UpscaleSwitch() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_UPSCALE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
/// The upscale gave up for this run (RunUpscale: kUpMissLimit game frames in a row it could not use): from then on the AA runs at the render size and the game's
/// own pass enlarges, as their engine_failed falls back to the native AA (OnDispatch). Without it a frame whose upscale fails keeps the jitter and the cleared
/// SMAA with nothing resolving them: a shimmering picture
std::atomic<bool> up_off{false};
std::atomic<u32> up_misses{0};
constexpr u32 kUpMissLimit = 30;
const UpscaleSizes& Sizes() {
    static const UpscaleSizes sizes = [] {
        // the one rule the menu uses too (TlgSettings::OutputSize / StartupRenderSize: the output is 1920x1080 without the patch, the game's own
        // default mode; the render size is the output size without TLG_RENDER_RESOLUTION, so no session then)
        int ow = 0, oh = 0, rw = 0, rh = 0;
        TlgSettings::OutputSize(ow, oh);
        TlgSettings::StartupRenderSize(rw, rh);
        UpscaleSizes z{.rw = static_cast<u32>(rw), .rh = static_cast<u32>(rh), .ow = static_cast<u32>(ow), .oh = static_cast<u32>(oh)};
        z.session = UpscaleSwitch() && z.rw != 0 && z.rh != 0 && z.rw <= z.ow && z.rh <= z.oh && (z.rw < z.ow || z.rh < z.oh);
        if (z.session) {
            LOG_INFO(Render_Vulkan, "vkb aa: render size {}x{}, output {}x{}: DLSS, XeSS, FSR 3.1 and FSR 4 upscale in place of the game's enlarge pass", z.rw, z.rh, z.ow,
                     z.oh);
        }
        return z;
    }();
    return sizes;
}
/// This frame is upscaled at the enlarge pass: an upscale session and an AA that upscales (TAA runs at the render size and the game's pass enlarges, as their
/// EngineUpscale: DLSS, XeSS or FSR only)
bool UpscaleNow() {
    const Kind k = Chosen();
    return Sizes().session && !up_off.load(std::memory_order_relaxed) && (k == Kind::Dlaa || k == Kind::Xess || k == Kind::Fsr3 || k == Kind::Fsr4);
}
/// What the combine of an upscaled frame leaves for its enlarge pass (under `mutex`)
struct Pending {
    Input motion, depth;
    std::array<float, 2> jitter{};
    bool cut{}, valid{};
    std::shared_ptr<const FgCamera::Frame> camera; ///< F2b G2
    u64 value = 0; ///< the submission the combine was recorded in
};
/// The combines' inputs, oldest first (under `mutex`). The recording threads record submissions side by side, so a later frame's combine can be stored
/// before an earlier frame's enlarge or HDR menu text takes its own: each one takes the newest combine of its own submission or an earlier one.
std::vector<Pending> up_pending;
constexpr size_t kPendingKeep = 8;
/// HDR upscale ordering: waits for earlier submissions before taking, takes on a runner thread (not ordered), inputs never taken (dropped)
std::atomic<u64> c_up_waits{0}, c_up_on_runner{0}, c_up_dropped{0};
void PushPending(Pending p) { // under `mutex`
    const auto at = std::upper_bound(up_pending.begin(), up_pending.end(), p.value, [](u64 v, const Pending& e) { return v < e.value; });
    up_pending.insert(at, std::move(p));
    if (up_pending.size() > kPendingKeep) {
        up_pending.erase(up_pending.begin());
        c_up_dropped.fetch_add(1, std::memory_order_relaxed);
    }
}
/// The newest combine recorded in submission `value` or before it; it and the older ones are taken (those of later submissions stay)
Pending TakePending(u64 value) {
    std::scoped_lock lock{mutex};
    const auto end = std::upper_bound(up_pending.begin(), up_pending.end(), value, [](u64 v, const Pending& e) { return v < e.value; });
    if (end == up_pending.begin()) {
        return {};
    }
    Pending p = std::move(*(end - 1));
    up_pending.erase(up_pending.begin(), end);
    return p;
}
/// HDR: the menu text and the HDR output pass share up_hdr and ui_active; waiting for the earlier submissions keeps them in frame order
void WaitEarlierForHdr() {
    if (Core::Vkb::Stream::RunnerSeq() != 0) {
        c_up_on_runner.fetch_add(1, std::memory_order_relaxed);
    } else if (Core::Vkb::Stream::WaitEarlierRecorded()) {
        c_up_waits.fetch_add(1, std::memory_order_relaxed);
    }
}
std::atomic<u64> c_up_runs{0}, c_up_replaced{0}, c_up_unusable{0}, c_up_no_frame{0}, c_up_not_now{0};
/// HDR upscale (RunUpscaleHdr): frames upscaled for the engine's HDR output pass, and frames it could not use
std::atomic<u64> c_up_hdr_runs{0}, c_up_hdr_unusable{0};
/// Record with no `dest`: the result stays in our output-size image (the output, or the sharpening image after an odd number of RCAS passes); its view
vk::ImageView kept_view{};
bool Record(vk::CommandBuffer cmd, const Input& s, const Input& m, const Input& d, u32 ow, u32 oh, bool ldr, vk::Image dest, std::array<float, 2> jitter,
            bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera);
/// The game's motion `m` (w x h) into motion_px as DLSS and frame generation read it: render pixels, previous - current (vkb_aa_motion.comp)
void ConvertMotion(vk::CommandBuffer cmd, const Input& m, u32 w, u32 h);
/// F2: this frame's depth (our copy) and motion_px into the FG slot of this run (px_index) for the presenter's frame generation
void FillFgSlot(vk::CommandBuffer cmd, const Input& d, u32 w, u32 h, std::array<float, 2> jitter, bool reset, std::shared_ptr<const FgCamera::Frame> fg_camera);
/// F2b: frame generation without an AA (the AA off or failed): only the FG inputs are made, at the combine
void RecordFgOnly(vk::CommandBuffer cmd, const Input& m, const Input& d, bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera);
bool Rgba8(vk::Format f) {
    return f == vk::Format::eR8G8B8A8Unorm || f == vk::Format::eR8G8B8A8Srgb;
}
} // namespace

bool PassFrameSwitch() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_AA_PASS_FRAME"); return e == nullptr || e[0] != '0'; }();
    return on;
}

// F1c state: written by the game's render thread only (NoteSceneDepth, OnCombineQueued); a pass worker reads its hand-over's copy (FrameState)
u64 scene_depth_view = 0;
u64 scene_depth_other = 0; ///< the scene depth is double-buffered (frames alternate two textures, census 2026-11-16): both recent ones count
std::array<float, 2> frame_jitter{};
u32 jitter_index = 0;
u64 frame_number = 0;                    ///< combines queued so far: the frame the render thread's draws belong to
std::unordered_set<u64> jittered_meshes; ///< TLG_VKB_AA_PASS_FRAME=0 only: the old set, shared by all drawing threads
std::atomic<u64> c_jittered{0}, c_jittered_meshes{0};
thread_local const FrameState* t_frame = nullptr; ///< a worker's pass: the state of its hand-over (UseFrameState)
/// The meshes this thread drew jittered with depth writes in its frame (the redraw rule in DrawJitter). Each drawing thread keeps its own and empties it on a new
/// frame number, on its own thread: nothing is shared, and nothing is cleared under another thread's insert (the crash: free() of a node a worker was inserting,
/// in OnCombineQueued). Measured 2026-12-04 (garden and canyon, G-buffer passes on the workers, 2700 frames): every matched redraw was on the thread that drew the
/// mesh first, and no redraw missed a mesh another thread drew later in the frame, so the decisions are the same as with the shared set.
struct MeshMemory {
    u64 frame{~0ull};
    std::unordered_set<u64> keys;
};
thread_local MeshMemory t_meshes;

FrameState LiveFrame() {
    return {frame_number, frame_jitter, scene_depth_view, scene_depth_other};
}

float Halton(u32 index, u32 base) {
    float f = 1.0f, r = 0.0f;
    for (u32 i = index; i > 0; i /= base) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
    }
    return r;
}

std::atomic<u64> c_depth_notes_on_workers{0};
void NoteSceneDepth(u64 depth_view_id) {
    if (t_frame != nullptr) [[unlikely]] {
        // the motion pass drawn by a pass worker: the frame state is the render thread's alone (a worker writing it would race its reads). Never seen (counters
        // 2026-12-04, 2 and 4 workers): counted, reported (aa.scene_depth_notes_on_workers) and left out; a hit means the motion pass moved to the workers and the
        // hand-over has to carry it back to the render thread
        if (c_depth_notes_on_workers.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_ERROR(Render_Vulkan, "vkb aa: the motion pass was drawn by a pass worker; its scene depth is not taken (aa.scene_depth_notes_on_workers)");
        }
        return;
    }
    if (depth_view_id != scene_depth_view) {
        scene_depth_other = scene_depth_view;
        scene_depth_view = depth_view_id;
    }
}

std::unordered_map<u64, std::array<u64, 4>> depth_census; ///< TLG_VKB_AA_CENSUS=1: depth id -> draws [write+geometry, write, test only, total] (drawing threads)
std::mutex census_mutex; ///< TLG_VKB_AA_CENSUS=1 only: the drawing threads and the combine share depth_census
bool CensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_AA_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

FrameState TakeFrameState() {
    return LiveFrame();
}

void UseFrameState(const FrameState* state) {
    t_frame = PassFrameSwitch() ? state : nullptr;
}

bool IsSceneDepth(u64 depth_view_id) {
    const FrameState now = t_frame != nullptr ? *t_frame : LiveFrame();
    return depth_view_id != 0 && (depth_view_id == now.scene_depth || depth_view_id == now.scene_depth_other);
}

bool DrawJitter(u64 depth_view_id, bool depth_write, bool geometry, bool samples_depth, u64 mesh_key, std::array<float, 2>& jitter) {
    if (CensusOn()) {
        std::scoped_lock lock{census_mutex};
        auto& c = depth_census[depth_view_id];
        c[0] += depth_write && geometry, c[1] += depth_write, c[2] += !depth_write, c[3] += 1;
    }
    const FrameState now = t_frame != nullptr ? *t_frame : LiveFrame();
    if (!JitterWanted() || !Running() || depth_view_id == 0 || (depth_view_id != now.scene_depth && depth_view_id != now.scene_depth_other)) {
        return false;
    }
    std::unordered_set<u64>* meshes = &jittered_meshes;
    if (PassFrameSwitch()) {
        if (t_meshes.frame != now.frame) {
            t_meshes.keys.clear();
            t_meshes.frame = now.frame;
        }
        meshes = &t_meshes.keys;
    }
    bool on = false;
    if (geometry && !samples_depth) {
        on = true;
        if (depth_write) {
            meshes->insert(mesh_key);
        }
    } else if (mesh_key != 0 && meshes->contains(mesh_key)) {
        on = true; // a redraw of a mesh drawn jittered into this depth takes the same shift (water over its pre-pass)
        c_jittered_meshes.fetch_add(1, std::memory_order_relaxed);
    }
    if (on) {
        jitter = now.jitter;
        c_jittered.fetch_add(1, std::memory_order_relaxed);
    }
    return on;
}

void NoteFrameCut(bool cut) {
    frame_cut.store(cut, std::memory_order_relaxed);
}

bool TakeFrameCut() {
    return frame_cut.exchange(false, std::memory_order_relaxed);
}

std::array<float, 2> OnCombineQueued() {
    const std::array<float, 2> used = frame_jitter;
    if (CensusOn()) {
        std::scoped_lock lock{census_mutex};
        static u32 frames = 0;
        if (++frames % 300 == 0) {
            std::string line;
            for (const auto& [id, c] : depth_census) {
                line += fmt::format(" [{:#x}: wg {} w {} t {} all {}]", id, c[0], c[1], c[2], c[3]);
            }
            LOG_WARNING(Render_Vulkan, "vkb aa census (300 frames): scene depth {:#x}, running {}:{}", scene_depth_view, Running(), line);
        }
        if (frames % 300 == 0) {
            depth_census.clear();
        }
    }
    if (!PassFrameSwitch()) {
        jittered_meshes.clear();
    }
    ++frame_number; // the render thread's mesh memory starts again at its next draw; a worker's at its next pass of a newer frame
    if (JitterWanted() && Running()) {
        // their JitterPhases: 8 at native size; issue 188: upscaling, 8 x (output / render)^2 (render width 1280 of 1920: 18)
        u32 phases = 8;
        if (UpscaleNow()) {
            const double ratio = static_cast<double>(Sizes().ow) / Sizes().rw;
            phases = static_cast<u32>(std::clamp(std::ceil(8.0 * ratio * ratio), 8.0, 256.0));
        }
        jitter_index = jitter_index % phases + 1;
        frame_jitter = {Halton(jitter_index, 2) - 0.5f, Halton(jitter_index, 3) - 0.5f};
    } else {
        frame_jitter = {};
    }
    return used;
}

bool Running() {
    return On() && !failed && c_runs.load(std::memory_order_relaxed) != 0;
}

bool FgInputsWanted() {
    return On() || Core::Vkb::DlssGlue::AnyFgWanted();
}

bool SmaaRowOffSwitch() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_SMAA_ROW_OFF"); return e == nullptr || e[0] != '0'; }();
    return on;
}

bool ClearGameSmaa() {
    if (Running()) {
        c_smaa_cleared_aa.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // their SkipGameSmaa's no_aa: the anti-aliasing row's Off (tlg_overlay.cpp: upscaler Off told apart from "Game's own (SMAA)" by game_smaa)
    const auto& settings = TlgSettings::Get();
    const bool row_off = settings.upscaler == TlgSettings::UpscalerOff && !settings.game_smaa && TlgSettings::RenderPreset() == TlgSettings::NativeAA &&
                         !TlgSettings::AaOn();
    if (row_off && SmaaRowOffSwitch()) {
        c_smaa_cleared_row_off.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    c_smaa_drawn.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void NoteMotionPass(std::span<const vk::Image> attachments, u32 color_count, bool has_depth) {
    c_motion_passes.fetch_add(1, std::memory_order_relaxed);
    if (color_count < 3 || !has_depth || attachments.size() < color_count + 1) {
        return;
    }
    Input s, m, d;
    if (!Facts(attachments[0], s) || !Facts(attachments[2], m) || !Facts(attachments[color_count], d)) {
        return;
    }
    std::scoped_lock lock{mutex};
    scene = s, motion = m, depth = d;
    ++inputs_serial;
    motion_handle.store(reinterpret_cast<u64>(static_cast<VkImage>(m.image)), std::memory_order_relaxed);
}

u64 MotionImageHandle() {
    return motion_handle.load(std::memory_order_relaxed);
}

void NoteMotionWritten() {
    last_motion_write_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    c_motion_writes.fetch_add(1, std::memory_order_relaxed);
}

bool UpscaleSession() {
    return Sizes().session;
}

bool RunUpscale(vk::CommandBuffer cmd, std::span<const vk::Image> reads, vk::Image target) {
    Pending p = TakePending(Core::Vkb::Stream::RecordingValue());
    if (!On() || instance == nullptr || failed || !UpscaleNow()) {
        // the AA does not upscale (Built-in = AA off, TAA, a failed AA, or switched so since the combine): the game's own pass enlarges, as theirs
        c_up_not_now.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!p.valid) {
        c_up_no_frame.fetch_add(1, std::memory_order_relaxed); // no scene frame before it (menus, loading, movies): the game's own pass, as theirs
        return false;
    }
    // the game's finished frame among the images the draw reads: 8-bit RGBA, the size of this frame's motion target (both are render-size targets)
    Input c, t;
    for (const vk::Image image : reads) {
        Input r;
        if (Facts(image, r) && !r.depth && Rgba8(r.format) && r.width == p.motion.width && r.height == p.motion.height) {
            c = r;
            break;
        }
    }
    const auto miss = [&](const char* why) {
        if (c_up_unusable.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "vkb aa: upscale inputs unusable ({}: {} image(s) read, target {} {}x{}, motion {}x{}, depth {}x{}); the game's own enlarge pass "
                        "draws", why, reads.size(), vk::to_string(t.format), t.width, t.height, p.motion.width, p.motion.height, p.depth.width, p.depth.height);
        }
        if (up_misses.fetch_add(1, std::memory_order_relaxed) + 1 >= kUpMissLimit && !up_off.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(Render_Vulkan, "vkb aa: upscaling off for this run after {} unusable frames in a row: the AA runs at the render size, the game's pass "
                        "enlarges", kUpMissLimit);
        }
        return false;
    };
    if (!c.image) {
        (void)Facts(target, t);
        return miss("no 8-bit frame at the render size");
    }
    if (!Facts(target, t) || t.depth || !Rgba8(t.format) || p.depth.width != c.width || p.depth.height != c.height) {
        return miss("target or depth");
    }
    // The real sizes, not the image extents: the game's targets are allocated aligned (their RenderTarget: a 1916x1078 scene in a 1916x1080 target, and the
    // launcher's render sizes are only rounded to even), so the extents can hold rows that are not picture. The scene covers the top-left render size; the
    // enlarge pass fills the output size of its target.
    const UpscaleSizes& z = Sizes();
    c.width = std::min(c.width, z.rw), c.height = std::min(c.height, z.rh);
    const u32 ow = std::min(t.width, z.ow), oh = std::min(t.height, z.oh);
    if (ow < c.width || oh < c.height) {
        return miss("output smaller than the frame");
    }
    Core::Vkb::Stream::BreakPass(cmd);
    Barrier(cmd);
    if (!Record(cmd, c, p.motion, p.depth, ow, oh, true, target, p.jitter, p.cut, std::move(p.camera))) {
        return false; // the AA could not be made: `failed` (Record), the AA is off as for a failed native AA
    }
    up_misses.store(0, std::memory_order_relaxed);
    c_up_replaced.fetch_add(1, std::memory_order_relaxed);
    return true;
}

/// The HDR upscale of this frame (`p`): the float scene result among `reads` upscaled by the chosen AA. `into_ui`: the result is blitted into up_hdr (the
/// interface draws into it next), else it stays in our output image (kept_view). `source` the render-size image it stands for, `upscaled` the result's view
bool UpscaleHdrFrame(vk::CommandBuffer cmd, Pending p, std::span<const vk::Image> reads, bool into_ui, vk::Image& source, vk::ImageView& upscaled) {
    if (!On() || instance == nullptr || failed || !UpscaleNow()) {
        c_up_not_now.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!p.valid) {
        c_up_no_frame.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // the HDR scene result among the images the pass samples: a float colour image at the size of this frame's motion target (both render-size targets)
    const auto is_float = [](vk::Format f) {
        return f == vk::Format::eR16G16B16A16Sfloat || f == vk::Format::eB10G11R11UfloatPack32 || f == vk::Format::eR32G32B32A32Sfloat ||
               f == vk::Format::eE5B9G9R9UfloatPack32;
    };
    Input c, any;
    for (const vk::Image image : reads) {
        Input r;
        if (Facts(image, r) && !r.depth && r.width == p.motion.width && r.height == p.motion.height) {
            any = r;
            if (is_float(r.format)) {
                c = r;
                break;
            }
        }
    }
    const auto miss = [&](const char* why) {
        if (c_up_hdr_unusable.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "vkb aa: HDR upscale inputs unusable ({}: {} image(s) read, render-size one {} {}x{}, motion {}x{}, depth {}x{}); the engine's HDR "
                        "output pass enlarges", why, reads.size(), vk::to_string(any.format), any.width, any.height, p.motion.width, p.motion.height, p.depth.width,
                        p.depth.height);
        }
        if (up_misses.fetch_add(1, std::memory_order_relaxed) + 1 >= kUpMissLimit && !up_off.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(Render_Vulkan, "vkb aa: upscaling off for this run after {} unusable HDR frames in a row: the AA runs at the render size, the engine's HDR pass "
                        "enlarges", kUpMissLimit);
        }
        return false;
    };
    if (!c.image) {
        return miss("no float HDR result at the render size");
    }
    if (p.depth.width != c.width || p.depth.height != c.height) {
        return miss("depth");
    }
    // the real sizes (the targets are allocated aligned, as in RunUpscale)
    const UpscaleSizes& z = Sizes();
    c.width = std::min(c.width, z.rw), c.height = std::min(c.height, z.rh);
    static std::atomic<bool> noted{false};
    if (!noted.exchange(true, std::memory_order_relaxed)) {
        LOG_INFO(Render_Vulkan, "vkb aa: HDR output: {} upscales the HDR scene result ({} {}x{}) to {}x{} for the engine's HDR output pass", KindName(Chosen()),
                 vk::to_string(c.format), c.width, c.height, z.ow, z.oh);
    }
    if (into_ui && !EnsureUpscaleHdr(z.ow, z.oh, c.format)) {
        return miss("the interface's float image could not be made");
    }
    Core::Vkb::Stream::BreakPass(cmd);
    Barrier(cmd);
    if (into_ui) {
        const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                                 .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{up_hdr},
                                                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
        // the result blitted into up_hdr (Record ends with a barrier)
        if (!Record(cmd, c, p.motion, p.depth, z.ow, z.oh, false, vk::Image{up_hdr}, p.jitter, p.cut, std::move(p.camera))) {
            return false;
        }
        upscaled = up_hdr_view;
    } else {
        kept_view = vk::ImageView{};
        // HDR colour in (as at the combine: FSR's HDR flags, DLSS / XeSS HDR), the result kept in our output image (no `dest`)
        if (!Record(cmd, c, p.motion, p.depth, z.ow, z.oh, false, vk::Image{}, p.jitter, p.cut, std::move(p.camera)) || !kept_view) {
            return false;
        }
        upscaled = kept_view;
    }
    up_misses.store(0, std::memory_order_relaxed);
    c_up_hdr_runs.fetch_add(1, std::memory_order_relaxed);
    source = c.image;
    return true;
}

bool RunUpscaleHdr(vk::CommandBuffer cmd, std::span<const vk::Image> reads, vk::Image& source, vk::ImageView& upscaled) {
    WaitEarlierForHdr();
    if (ui_active) {
        // the interface drew into up_hdr (HdrUiTarget upscaled the frame before it): the HDR output pass samples that one, no second upscale
        ui_active = false;
        if (up_hdr == VK_NULL_HANDLE || std::find(reads.begin(), reads.end(), ui_frame) == reads.end()) {
            c_ui_unused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        Core::Vkb::Stream::BreakPass(cmd);
        Barrier(cmd);
        source = ui_frame;
        upscaled = up_hdr_view;
        c_ui_used.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return UpscaleHdrFrame(cmd, TakePending(Core::Vkb::Stream::RecordingValue()), reads, false, source, upscaled);
}

/// Issue 347 switch TLG_VKB_HDR_UI_ENLARGE (default on): the HDR interface gets its output-size image also when the AA does not upscale the frame.
/// TLG_VKB_HDR_UI_ENLARGE=0: the old way (the interface stays in the render-size frame then: start logos and menus off centre, too big, cut off)
static bool HdrUiEnlargeSwitch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_HDR_UI_ENLARGE");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

bool HdrUiDraw(float width, bool clip_disabled, bool count) {
    static const bool off = [] {
        const char* e = std::getenv("TLG_VKB_HDR_UI");
        return e != nullptr && e[0] == '0';
    }();
    // the frame is drawn below the output size (an upscale session: the Quality row): the interface's output-size viewport does not fit it, whether the
    // AA upscales this frame or not (HdrUiTarget enlarges plainly then)
    if (off || clip_disabled || width <= static_cast<float>(Sizes().rw) + 0.5f) {
        return false;
    }
    // issue 347: also when the AA does not upscale, while the game draws its HDR output (its interface then goes into the float frame that the HDR
    // output pass enlarges; in SDR it is drawn after the game's own enlarge pass and never comes here)
    if (UpscaleNow() || (HdrUiEnlargeSwitch() && Sizes().session && game_hdr.load(std::memory_order_relaxed))) {
        return true;
    }
    if (count && Sizes().session && game_hdr.load(std::memory_order_relaxed)) {
        c_ui_left_small.fetch_add(1, std::memory_order_relaxed); // the fault of issue 347 (switch off, or the AA neither upscales nor the switch is on)
    }
    return false;
}

void NoteGameHdr(bool hdr) {
    game_hdr.store(hdr, std::memory_order_relaxed);
}

void HdrOutputPassRecorded() {
    hdr_out_passes.fetch_add(1, std::memory_order_relaxed);
    if (ui_active && HdrUiEnlargeSwitch()) {
        // the interface image of this frame was not taken by the pass (RunUpscaleHdr did not run for it): counted, and not used for the next frame
        ui_active = false;
        c_ui_unused.fetch_add(1, std::memory_order_relaxed);
    }
}

/// Issue 347: the interface's output-size image when the AA does not upscale this frame (AA off or not upscaling, an AA that failed or was switched off
/// after unusable frames, or no scene combine before the interface: start logos, menus, loading screens). The render-size float frame is enlarged plainly
/// (linear blit, as the normal renderer's EnlargeEngineHdr) into up_hdr; the interface draws there and the HDR output pass samples it (RunUpscaleHdr),
/// as after an upscale. Without it the interface drew into the render-size frame with its output-size viewport and the HDR output pass blew that up.
bool EnlargeHdrForUi(vk::CommandBuffer cmd, vk::Image frame) {
    const UpscaleSizes& z = Sizes();
    Input f;
    const auto refuse = [](u32 reason, const char* why) {
        // said once per reason in the log; the counters keep the number (the interface then stays in the render-size frame, as before issue 347)
        static std::array<std::atomic<bool>, 4> said{};
        c_ui_plain_failed[reason].fetch_add(1, std::memory_order_relaxed);
        if (!said[reason].exchange(true, std::memory_order_relaxed)) {
            LOG_ERROR(Render_Vulkan, "vkb aa: the HDR interface could not be enlarged to the output size ({}): it stays in the render-size frame", why);
        }
        return false;
    };
    if (instance == nullptr || !z.session || !Facts(frame, f) || f.depth) {
        return refuse(0, "its frame is not a known colour image of an upscale session");
    }
    if (f.width >= z.ow || f.height >= z.oh) {
        return refuse(3, "its frame is at the output size already");
    }
    // the real render size (the targets are allocated aligned, as in UpscaleHdrFrame)
    const u32 w = std::min(f.width, z.rw), h = std::min(f.height, z.rh);
    // asked once per format: a linear blit from the frame's format into the same format (B10G11R11 on every driver seen; the AA path blits into up_hdr too)
    static std::mutex format_mutex;
    static std::unordered_map<VkFormat, bool> format_ok;
    bool can_blit = false;
    {
        std::scoped_lock lock{format_mutex};
        const auto it = format_ok.find(static_cast<VkFormat>(f.format));
        if (it != format_ok.end()) {
            can_blit = it->second;
        } else {
            const vk::FormatFeatureFlags have = instance->GetPhysicalDevice().getFormatProperties(f.format).optimalTilingFeatures;
            const vk::FormatFeatureFlags need = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
            can_blit = (have & need) == need;
            format_ok.emplace(static_cast<VkFormat>(f.format), can_blit);
        }
    }
    if (!can_blit) {
        return refuse(1, "the driver cannot blit its format with a linear filter");
    }
    if (!EnsureUpscaleHdr(z.ow, z.oh, f.format)) {
        return refuse(2, "the output-size float image could not be made");
    }
    Core::Vkb::Stream::BreakPass(cmd);
    Barrier(cmd);
    const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                             .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{up_hdr},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
    const vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    const vk::ImageBlit region{.srcSubresource = layers,
                               .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
                               .dstSubresource = layers,
                               .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(z.ow), s32(z.oh), 1}}};
    cmd.blitImage(frame, vk::ImageLayout::eGeneral, vk::Image{up_hdr}, vk::ImageLayout::eGeneral, region, vk::Filter::eLinear);
    Barrier(cmd);
    c_ui_plain.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool HdrUiTarget(vk::CommandBuffer cmd, vk::Image frame, vk::Image depth_image, HdrUiTargets& out) {
    WaitEarlierForHdr();
    Pending p = TakePending(Core::Vkb::Stream::RecordingValue()); // valid: a frame not upscaled yet (a new combine since the last interface draw)
    const u64 epoch = hdr_out_passes.load(std::memory_order_relaxed);
    // issue 347: an HDR output pass since the fill = a new frame (with the switch; =0: as before)
    if (!ui_active || p.valid || frame != ui_frame || (HdrUiEnlargeSwitch() && epoch != ui_epoch)) {
        ui_active = false;
        vk::Image source{};
        vk::ImageView view{};
        // the AA's upscale when it upscales this frame; else (or when it could not) the plain enlargement (issue 347)
        const bool upscaled = UpscaleNow() && UpscaleHdrFrame(cmd, std::move(p), std::span<const vk::Image>{&frame, 1}, true, source, view);
        if (!upscaled && !(HdrUiEnlargeSwitch() && EnlargeHdrForUi(cmd, frame))) {
            return false;
        }
        ui_active = true, ui_frame = frame, ui_epoch = epoch;
        c_ui_frames.fetch_add(1, std::memory_order_relaxed);
    }
    out = {};
    if (depth_image) {
        Input d;
        if (!Facts(depth_image, d) || !d.depth || !EnsureUiDepth(up_hdr_w, up_hdr_h, d.format)) {
            // the frame is upscaled already: the HDR output pass samples it without this draw (better than a second upscale); counted and said once
            static std::atomic<bool> said{false};
            c_ui_no_depth.fetch_add(1, std::memory_order_relaxed);
            if (!said.exchange(true, std::memory_order_relaxed)) {
                LOG_ERROR(Render_Vulkan, "vkb aa: an HDR interface draw is lost: its output-size depth/stencil stand-in could not be made");
            }
            return false;
        }
        if (ui_depth_frame != c_ui_frames.load(std::memory_order_relaxed)) {
            // cleared once per frame (depth 1, stencil 0, as a fresh target): the interface does not test against the scene
            ui_depth_frame = c_ui_frames.load(std::memory_order_relaxed);
            const vk::ImageAspectFlags aspect = HasStencil(d.format) ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                                                                     : vk::ImageAspectFlagBits::eDepth;
            Core::Vkb::Stream::BreakPass(cmd);
            const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                     .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                                     .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                                                     .image = vk::Image{ui_depth}, .subresourceRange = {aspect, 0, 1, 0, 1}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
            const vk::ClearDepthStencilValue clear{1.0f, 0};
            const vk::ImageSubresourceRange range{aspect, 0, 1, 0, 1};
            cmd.clearDepthStencilImage(vk::Image{ui_depth}, vk::ImageLayout::eGeneral, clear, range);
            Barrier(cmd);
        }
        out.depth_image = vk::Image{ui_depth}, out.depth = ui_depth_view;
    }
    out.color_image = vk::Image{up_hdr}, out.color = up_hdr_view, out.extent = vk::Extent2D{up_hdr_w, up_hdr_h};
    c_ui_draws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void BeforeCombine(vk::CommandBuffer cmd, std::array<float, 2> jitter, bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera) {
    if (instance != nullptr && switch_due.exchange(false, std::memory_order_acq_rel)) [[unlikely]] {
        const Kind before = Chosen();
        DestroyContext(); // idles the device first: frames already sent may still use the old AA's images
        if (before == Kind::Dlaa) {
            Core::Vkb::DlssGlue::Release(instance->GetDevice());
        } else if (before == Kind::Xess) {
            Core::Vkb::XessGlue::Release();
        }
        failed = false; // a new choice gets a new try
        frame_id = 0;
        ctx_w = ctx_h = 0;
        const Kind next = MenuKind(requested_code.load(std::memory_order_relaxed), *instance);
        active.store(next, std::memory_order_relaxed);
        c_switches.fetch_add(1, std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan, "vkb aa: the menu's anti-aliasing changed ({}): {} -> {}", TlgSettings::UpscalerName(requested_code.load(std::memory_order_relaxed)),
                 KindName(before), KindName(next));
    }
    // F2b: frame generation without an AA (off, or failed): only its inputs are made here
    const bool fg_only = (!On() || failed) && Core::Vkb::DlssGlue::AnyFgWanted();
    if (instance == nullptr || ((!On() || failed) && !fg_only)) {
        return;
    }
    Input s, m, d;
    {
        std::scoped_lock lock{mutex};
        if (inputs_serial == used_serial) {
            // F2b: no sky draw this frame (indoors, a cave, a camera that does not see the sky): the G-buffer passes still wrote the learned motion image.
            // Within 250 ms of such a write the learned images are used (a menu or a load draws no 3D: the AA stops as before). The GPU runs this combine
            // after the frame's G-buffer passes (stream order), so the images hold this frame.
            const s64 since = std::chrono::steady_clock::now().time_since_epoch().count() - last_motion_write_ns.load(std::memory_order_relaxed);
            const bool written = motion.image && since >= 0 && since < std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::milliseconds(250)).count();
            Input cs, cm, cd;
            const bool still = written && Facts(scene.image, cs) && Facts(motion.image, cm) && Facts(depth.image, cd) && cs.format == scene.format &&
                               cs.width == scene.width && cm.format == motion.format && cm.width == motion.width && cd.format == depth.format && cd.width == depth.width;
            if (!still) {
                if (written) {
                    c_learned_gone.fetch_add(1, std::memory_order_relaxed); // the learned images were made again (a resolution change): wait for a sky draw
                    motion_handle.store(0, std::memory_order_relaxed);
                }
                c_no_inputs.fetch_add(1, std::memory_order_relaxed);
                return; // no motion pass since the last run: a menu, a loading screen
            }
            c_runs_without_sky.fetch_add(1, std::memory_order_relaxed);
        }
        used_serial = inputs_serial;
        s = scene, m = motion, d = depth;
    }
    const u32 w = s.width, h = s.height;
    if (s.format != vk::Format::eB10G11R11UfloatPack32 || m.format != vk::Format::eR16G16Sfloat || m.width != w || m.height != h || d.width != w || d.height != h ||
        !d.depth) {
        if (c_unusable.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "vkb aa: inputs unusable (scene {} {}x{}, motion {} {}x{}, depth {} {}x{})", vk::to_string(s.format), s.width, s.height,
                        vk::to_string(m.format), m.width, m.height, vk::to_string(d.format), d.width, d.height);
        }
        return;
    }
    if (fg_only) {
        RecordFgOnly(cmd, m, d, camera_cut, std::move(fg_camera));
        return;
    }
    if (UpscaleNow()) {
        // issue 188: this frame is upscaled at the game's enlarge pass (RunUpscale), from its finished frame; the motion and depth of now go with it
        std::scoped_lock lock{mutex};
        PushPending({.motion = m, .depth = d, .jitter = jitter, .cut = camera_cut, .valid = true, .camera = std::move(fg_camera),
                     .value = Core::Vkb::Stream::RecordingValue()});
        return;
    }
    (void)Record(cmd, s, m, d, w, h, false, s.image, jitter, camera_cut, std::move(fg_camera));
}

namespace {
void ConvertMotion(vk::CommandBuffer cmd, const Input& m, u32 w, u32 h) {
    const vk::DescriptorImageInfo game_info{.imageView = ViewOf(m.image, m.format, vk::ImageAspectFlagBits::eColor), .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo px_info{.imageView = motion_px_view, .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &game_info},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &px_info},
    }};
    const vk::ImageMemoryBarrier2 px_barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader, .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{motion_px},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &px_barrier});
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, motion_pipeline);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, motion_layout, 0, writes);
    const std::array<float, 2> size{static_cast<float>(w), static_cast<float>(h)};
    cmd.pushConstants(motion_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(size), size.data());
    cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
    Barrier(cmd);
}

void FillFgSlot(vk::CommandBuffer cmd, const Input& d, u32 w, u32 h, std::array<float, 2> jitter, bool reset, std::shared_ptr<const FgCamera::Frame> fg_camera) {
    const vk::Image copy{depth_copies[px_index]};
    const vk::ImageMemoryBarrier2 to_dst{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = copy,
                                         .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
    const vk::ImageCopy region{.srcSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
                               .extent = {w, h, 1}};
    cmd.copyImage(d.image, vk::ImageLayout::eGeneral, copy, vk::ImageLayout::eGeneral, region);
    Barrier(cmd);
    std::scoped_lock fg_lock{fg_mutex};
    fg_slots[px_index] = {.inputs = {.depth = copy, .motion = vk::Image{motion_px}, .depth_view = depth_copy_views[px_index], .motion_view = motion_px_view,
                                     .depth_format = d.format, .width = w, .height = h, .jitter_x = jitter[0], .jitter_y = jitter[1], .reset = reset,
                                     .camera = std::move(fg_camera)},
                          .value = Core::Vkb::Stream::RecordingValue(),
                          .serial = ++fg_serial};
    // F2b: the frame's final quad notes the display buffer it draws (the presenter takes this frame's inputs for that buffer) and, for DLSS, adds its image
    // before the interface (NoteFinalQuad)
    hudless_due = true;
}

void RecordFgOnly(vk::CommandBuffer cmd, const Input& m, const Input& d, bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera) {
    const u32 w = d.width, h = d.height;
    if (fg_only_failed) {
        return;
    }
    if (depth_copies[0] != VK_NULL_HANDLE && depth_copy_format != d.format) {
        IdleDevice(instance->GetDevice()); // the presenter may read the old copies
        DestroyDepthCopies();
    }
    if (!EnsureDlaa(w, h) || !EnsureDepthCopies(w, h, d.format)) { // EnsureDlaa: the motion pipeline and images (and this run's slot), shared with the AAs
        LOG_ERROR(Render_Vulkan, "vkb frame generation: its inputs could not be made without an AA; off for this run");
        fg_only_failed = true;
        return;
    }
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    const bool reset = camera_cut || last == std::chrono::steady_clock::time_point{} || now - last > std::chrono::milliseconds(100);
    last = now;
    Core::Vkb::Stream::BreakPass(cmd);
    Barrier(cmd);
    ConvertMotion(cmd, m, w, h);
    FillFgSlot(cmd, d, w, h, {0.0f, 0.0f}, reset, std::move(fg_camera)); // no AA: the scene is drawn without our jitter
    c_fg_only_runs.fetch_add(1, std::memory_order_relaxed);
}

/// The AA of one frame: `s` the colour (the HDR scene colour at the combine; issue 188: the game's finished 8-bit frame at its enlarge pass, `ldr`), `m` and `d`
/// the motion pass's motion and depth at the render size `s.width` x `s.height`; the result (`ow` x `oh`) goes into `dest` (the scene colour itself at the combine,
/// the enlarge pass's target). False: nothing was written into `dest`
bool Record(vk::CommandBuffer cmd, const Input& frame, const Input& m, const Input& d, u32 ow, u32 oh, bool ldr, vk::Image dest, std::array<float, 2> jitter,
            bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera) {
    const u32 w = frame.width, h = frame.height;
    // FSR's camera (its depth reconstruction and disocclusion): the game's own (FgCamera, the main view record); the old stand-ins when none was read
    const bool real_camera = fg_camera != nullptr;
    const float cam_near = real_camera ? fg_camera->camera.near_plane : 0.1f, cam_far = real_camera ? fg_camera->camera.far_plane : 3000.0f,
                cam_fov = real_camera ? fg_camera->camera.fov : 1.0f;
    (real_camera ? c_fsr_camera_real : c_fsr_camera_standin).fetch_add(Chosen() == Kind::Fsr3 || Chosen() == Kind::Fsr4 ? 1 : 0, std::memory_order_relaxed);
    // the 8-bit frame is gamma encoded: read as sRGB the AA works in linear light, and the result is encoded once on the way back (their RunGameUpscale:
    // "read it through an sRGB view so the upscaler works in linear light"); here through our sRGB copy of it (MakeUpscaleSrgb)
    const vk::Format cfmt = ldr ? vk::Format::eR8G8B8A8Srgb : frame.format;
    Input s = frame;
    if (depth_copies[0] != VK_NULL_HANDLE && depth_copy_format != d.format) {
        IdleDevice(instance->GetDevice()); // the presenter may read the old copies
        DestroyDepthCopies();
    }
    const bool context_ok = EnsureContext(w, h, ow, oh, ldr); // may turn a chosen FSR 4 into FSR 3.1 (missing model files, a fault)
    if (context_ok && ldr) {
        const vk::ImageMemoryBarrier2 to_in{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                            .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{up_in},
                                            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_in});
        const vk::ImageCopy in_copy{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                    .extent = {w, h, 1}};
        cmd.copyImage(frame.image, vk::ImageLayout::eGeneral, vk::Image{up_in}, vk::ImageLayout::eGeneral, in_copy);
        Barrier(cmd);
        s = {.image = vk::Image{up_in}, .format = vk::Format::eR8G8B8A8Srgb, .width = w, .height = h, .depth = false};
    }
    // the motion in render pixels, previous - current: what DLSS, XeSS, FSR 4 and TAA read (the normal renderer gives XeSS, FSR 4 and TAA the same as
    // DLSS: their RecordGameMotion, mode 2 without a camera), and frame generation
    const bool want_px = LibraryAa() || Chosen() == Kind::Fsr4 || Chosen() == Kind::Taa || Core::Vkb::DlssGlue::AnyFgWanted();
    if (!context_ok || (want_px && !EnsureDlaa(w, h)) || (Core::Vkb::DlssGlue::AnyFgWanted() && !EnsureDepthCopies(w, h, d.format))) {
        HandOverLine(nullptr); // a hand-over waiting for an AA that could not be made
        failed = true;
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    float frame_ms = std::chrono::duration<float, std::milli>(now - last_run).count();
    // fresh history after a gap (menu, load) or on the engine's camera cut (api-contract.md K4: the frame the engine clears its own TAA history in)
    const bool reset = frame_id == 0 || frame_ms > 100.0f || camera_cut;
    if (camera_cut) {
        const u64 cuts = c_cut_resets.fetch_add(1, std::memory_order_relaxed) + 1;
        static u64 last_cut_run = 0;
        const u64 run = c_runs.load(std::memory_order_relaxed);
        if (run != last_cut_run + 1) { // the first frame of a run of cut frames (a paused or zero-step stretch is one run)
            LOG_WARNING(Render_Vulkan, "vkb aa: camera cut at AA run {} (cut frames so far {})", run, cuts);
        }
        last_cut_run = run;
    }
    if (frame_ms <= 0.0f || frame_ms > 200.0f) {
        frame_ms = 16.6f;
    }
    last_run = now;
    if (reset) {
        c_resets.fetch_add(1, std::memory_order_relaxed);
    }

    Barrier(cmd);
    // the output starts each frame in GENERAL (FSR writes all of it)
    const vk::ImageMemoryBarrier2 out_barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                              .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                              .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                                              .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{output},
                                              .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &out_barrier});

    static const float sharpness = [] { const char* e = std::getenv("TLG_VKB_AA_SHARPNESS"); return e != nullptr ? static_cast<float>(std::atof(e)) : 0.5f; }();
    // issue 42 (part s): the player's Sharpening setting, read each frame (the menu changes it live), as the normal renderer: 0..100% is the AA's own
    // RCAS (FSR 3.1's; DLAA has none, so one RCAS pass stands in), every 100% above adds one RCAS pass, the last one partial (their ExtraSharpen)
    const bool setting_sharpen = PicturePart('s') && sharpen_img != VK_NULL_HANDLE && EnsureRcas();
    const auto& settings = TlgSettings::Get();
    const float wanted = !setting_sharpen ? std::min(std::max(sharpness, 0.0f), 1.0f) : settings.sharpen ? std::clamp(settings.sharpness.load(), 0.0f, 4.0f) : 0.0f;
    const float own = std::min(wanted, 1.0f); ///< the AA's own share
    static const bool sharpness_env_set = std::getenv("TLG_VKB_AA_SHARPNESS") != nullptr;
    if (setting_sharpen && sharpness_env_set && !sharpness_env_noted.exchange(true, std::memory_order_relaxed)) {
        // rule 5: the old value is not swapped silently (also in the report: picture_settings.sharpness_env_ignored)
        LOG_INFO(Render_Vulkan, "vkb aa: TLG_VKB_AA_SHARPNESS is not used: the player's Sharpening setting applies (TLG_VKB_PICTURE_SETTINGS part s)");
    }
    if (want_px) {
        ConvertMotion(cmd, m, w, h);
        if (Core::Vkb::DlssGlue::AnyFgWanted()) { // F2: this frame's depth (our copy) and motion for the presenter's frame generation
            FillFgSlot(cmd, d, w, h, jitter, reset, std::move(fg_camera));
        }
    }
    if (Chosen() == Kind::Fsr4) {
        namespace F4 = Core::Vkb::Fsr4;
        if (!EnsureFsr4Inputs(w, h, cfmt, d.format)) {
            Fsr4Fault("its input images could not be made");
            Barrier(cmd);
            return false;
        }
        // this frame's scene colour and depth into our copies (the depth aspect only), both left in GENERAL
        const std::array<vk::ImageMemoryBarrier2, 2> to_dst{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
             .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{f4_color},
             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
            {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
             .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{f4_depth},
             .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}},
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(to_dst.size()), .pImageMemoryBarriers = to_dst.data()});
        const vk::ImageCopy color_region{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                         .extent = {w, h, 1}};
        const vk::ImageCopy depth_region{.srcSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
                                         .extent = {w, h, 1}};
        cmd.copyImage(s.image, vk::ImageLayout::eGeneral, vk::Image{f4_color}, vk::ImageLayout::eGeneral, color_region);
        cmd.copyImage(d.image, vk::ImageLayout::eGeneral, vk::Image{f4_depth}, vk::ImageLayout::eGeneral, depth_region);
        Barrier(cmd);
        F4::Frame f{.cmd = cmd,
                    .color = {vk::Image{f4_color}, f4_color_view, w, h},
                    .depth = {vk::Image{f4_depth}, f4_depth_view, w, h},
                    .motion = {vk::Image{motion_px}, motion_px_view, w, h},
                    .output = {vk::Image{output}, output_view, ow, oh}};
        // the normal renderer's jitter sign rule for FSR 4 (their RecordFsr4: the same convention as FSR 3, flipped by the menu's invert setting)
        const float sign = settings.fsr4_invert_jitter.load() ? -1.0f : 1.0f;
        f.jitter = {sign * jitter[0], sign * jitter[1]};
        f.frame_ms = frame_ms;
        f.near_plane = cam_near, f.far_plane = cam_far, f.vertical_fov = cam_fov; // the game's camera (stand-ins when none was read)
        f.sharpness = own;
        f.reset = reset;
        f.auto_exposure = settings.fsr4_auto_exposure.load();
        ++frame_id;
        if (!F4::Record(f)) {
            Fsr4Fault(F4::Problem()); // this frame keeps the scene colour as drawn; FSR 3.1 from the next one
            Barrier(cmd);
            return false;
        }
        c_fsr4_runs.fetch_add(1, std::memory_order_relaxed);
        goto copy_back;
    }
    if (Chosen() == Kind::Taa) {
        // their RecordTaa: the histories alternate between read and write (a reset starts both from nothing; the shader then reads no history)
        std::array<vk::ImageMemoryBarrier2, 2> hist_barriers{};
        for (u32 i = 0; i < hist_barriers.size(); ++i) {
            hist_barriers[i] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageWrite,
                                .oldLayout = reset ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
                                .image = vk::Image{taa_hist[i]}, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        }
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(hist_barriers.size()), .pImageMemoryBarriers = hist_barriers.data()});
        // their bindings: colour, depth, motion (pixels), history read; result, history written, diagnostic (their TLG_TAA_DIAGNOSTICS only, never written
        // here: diagnostics 0, so the output stands in)
        const std::array<vk::ImageView, 7> views{ViewOf(s.image, s.format, vk::ImageAspectFlagBits::eColor), ViewOf(d.image, d.format, vk::ImageAspectFlagBits::eDepth),
                                                 motion_px_view, taa_hist_views[1 - taa_next], output_view, taa_hist_views[taa_next], output_view};
        std::array<vk::DescriptorImageInfo, 7> infos{};
        std::array<vk::WriteDescriptorSet, 7> writes{};
        for (u32 i = 0; i < infos.size(); ++i) {
            infos[i] = {.sampler = i < 4 ? taa_sampler : vk::Sampler{}, .imageView = views[i], .imageLayout = vk::ImageLayout::eGeneral};
            writes[i] = {.dstBinding = i, .descriptorCount = 1,
                         .descriptorType = i < 4 ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage, .pImageInfo = &infos[i]};
        }
        // their push constants: the jitter, the reset, the A/B toggles (TLG_TOGGLE_FILE bits 51-55, default all off) and the camera for the depth test
        // (current projection, previous projection, row Z of previous view * inverse view). The new engine reads no camera, and the normal renderer finds
        // none in this game either (CameraMotion::OnConstants; its logs say "no game camera"): both give zeros, the same depth test
        struct Params {
            std::array<float, 2> jitter;
            u32 reset, pad;
            std::array<std::array<float, 4>, 3> depth;
        } params{jitter, reset ? 1u : 0u, 0u, {}};
        static_assert(sizeof(Params) == 64);
        params.pad |= (TlgToggle::Disabled(TlgToggle::TaaTonemapBlend) ? 1u << 8 : 0u) | (TlgToggle::Disabled(TlgToggle::TaaClip) ? 2u << 8 : 0u) |
                      (TlgToggle::Disabled(TlgToggle::TaaVariance) ? 4u << 8 : 0u) | (TlgToggle::Disabled(TlgToggle::TaaFilter) ? 8u << 8 : 0u) |
                      (TlgToggle::Disabled(TlgToggle::TaaKeepNearerHistory) ? 16u << 8 : 0u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, taa_pipeline);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, taa_layout, 0, writes);
        cmd.pushConstants(taa_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params), &params);
        cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
        taa_next = 1 - taa_next;
        ++frame_id;
        c_taa_runs.fetch_add(1, std::memory_order_relaxed);
        goto copy_back;
    }
    if (Chosen() == Kind::Dlaa) {
        using Core::Vkb::DlssGlue::Image;
        const Image color{s.image, ViewOf(s.image, cfmt, vk::ImageAspectFlagBits::eColor), cfmt, vk::ImageAspectFlagBits::eColor, w, h};
        const Image dimg{d.image, ViewOf(d.image, d.format, vk::ImageAspectFlagBits::eDepth), d.format, vk::ImageAspectFlagBits::eDepth, w, h};
        const Image mimg{vk::Image{motion_px}, motion_px_view, vk::Format::eR16G16Sfloat, vk::ImageAspectFlagBits::eColor, w, h};
        const Image oimg{vk::Image{output}, output_view, vk::Format::eR16G16B16A16Sfloat, vk::ImageAspectFlagBits::eColor, ow, oh};
        ++frame_id; // the history counter both paths share (a reset only after a gap)
        if (!Core::Vkb::DlssGlue::Run(instance->GetDevice(), cmd, color, dimg, mimg, oimg, jitter[0], jitter[1], reset, frame_ms, setting_sharpen ? 0.0f : own,
                                       !ldr || DlssLinearInput())) {
            if (DlaaFallbackSwitch()) {
                // issue 99: this frame keeps the scene colour as drawn; the AA that takes over runs from the next one (EnsureContext makes it)
                std::string why;
                if (Core::Vkb::DlssGlue::Usable(why)) {
                    why = "DLSS did not run on a frame";
                }
                HandOver(From::Dlaa, *instance, why, true);
                Core::Vkb::DlssGlue::Release(instance->GetDevice()); // DLAA is not used again this session
                Barrier(cmd);
                return false;
            }
            LOG_ERROR(Render_Vulkan, "vkb aa: DLAA failed; AA off"); // TLG_VKB_DLAA_FALLBACK=0: the old way
            failed = true;
            c_failed.fetch_add(1, std::memory_order_relaxed);
            Barrier(cmd);
            return false;
        }
        goto copy_back;
    }
    if (Chosen() == Kind::Xess) {
        // the inputs DLAA gets (the normal renderer's RecordXess gives XeSS what it gives DLSS): the scene colour and depth, the motion in render pixels,
        // the jitter this frame's geometry had; XeSS has no sharpening of its own (the RCAS passes after it, as DLAA)
        using Core::Vkb::XessGlue::Image;
        // issue 188: at the game's enlarge pass (`ldr`) the game's 8-bit frame read as sRGB goes in, the output has the output size (their RunGameUpscale)
        const Image color{s.image, ViewOf(s.image, cfmt, vk::ImageAspectFlagBits::eColor), cfmt, vk::ImageAspectFlagBits::eColor, w, h};
        const Image dimg{d.image, ViewOf(d.image, d.format, vk::ImageAspectFlagBits::eDepth), d.format, vk::ImageAspectFlagBits::eDepth, w, h};
        const Image mimg{vk::Image{motion_px}, motion_px_view, vk::Format::eR16G16Sfloat, vk::ImageAspectFlagBits::eColor, w, h};
        const Image oimg{vk::Image{output}, output_view, vk::Format::eR16G16B16A16Sfloat, vk::ImageAspectFlagBits::eColor, ow, oh};
        ++frame_id;
        std::string why;
        if (!Core::Vkb::XessGlue::Run(instance->GetDevice(), cmd, color, dimg, mimg, oimg, jitter[0], jitter[1], reset, !ldr, why)) {
            // as DLAA (issue 99) and the normal renderer's XeSS ("XeSS failed; falling back to FSR 3.1"): this frame keeps the scene colour as drawn,
            // FSR 3.1 runs from the next one (the hand-over line says which step failed)
            HandOver(From::Xess, *instance, why, true);
            Core::Vkb::XessGlue::Release();
            Barrier(cmd);
            return false;
        }
        c_xess_runs.fetch_add(1, std::memory_order_relaxed);
        goto copy_back;
    }
    {
    FfxVkPortableUpscaleDispatchInfo info{};
    info.structSize = sizeof(info);
    info.commandBuffer = cmd;
    // (the upscale's input is our sRGB copy: transfer and sampled use only, MakeUpscaleSrgb)
    const VkImageUsageFlags color_usage = ldr ? VkImageUsageFlags{VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT}
                                              : static_cast<VkImageUsageFlags>(UsageOf(s));
    info.color = Describe(s.image, static_cast<VkFormat>(cfmt), w, h, color_usage, VK_IMAGE_ASPECT_COLOR_BIT,
                          FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.depth = Describe(d.image, static_cast<VkFormat>(d.format), w, h, static_cast<VkImageUsageFlags>(UsageOf(d)), VK_IMAGE_ASPECT_DEPTH_BIT,
                          FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    // the game's motion target: UV units, current - previous, unjittered (their camera_motion.comp mode 2); FSR wants pixels toward the previous frame
    info.motionVectors = Describe(m.image, static_cast<VkFormat>(m.format), w, h, static_cast<VkImageUsageFlags>(UsageOf(m)), VK_IMAGE_ASPECT_COLOR_BIT,
                                  FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.output = Describe(output, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    info.exposure.structSize = sizeof(info.exposure);
    info.reactiveMask.structSize = sizeof(info.reactiveMask);
    info.transparencyAndCompositionMask.structSize = sizeof(info.transparencyAndCompositionMask);
    info.jitterOffset = {jitter[0], jitter[1]}; // F1c: the offset this frame's geometry had (pixels; their sign convention)
    info.motionVectorScale = {-static_cast<float>(w), -static_cast<float>(h)};
    info.renderSize = {w, h};
    info.outputSize = {ow, oh};
    info.frameTimeMilliseconds = frame_ms;
    info.preExposure = 1.0f;
    info.cameraNear = cam_near; // the game's camera (stand-ins when none was read)
    info.cameraFar = cam_far;
    info.cameraVerticalFovRadians = cam_fov;
    info.viewSpaceToMeters = 1.0f;
    info.sharpness = own;
    info.enableSharpening = own > 0.0f ? VK_TRUE : VK_FALSE;
    info.reset = reset ? VK_TRUE : VK_FALSE;
    info.frameId = frame_id++;
    FfxVkPortableUpscaleCreateInfo create_info{};
    create_info.structSize = sizeof(create_info);
    create_info.flags = ldr ? 0u : (FFX_VK_PORTABLE_CONTEXT_HDR_COLOR_INPUT | FFX_VK_PORTABLE_CONTEXT_AUTO_EXPOSURE);
    create_info.maxRenderSize = {w, h};
    create_info.maxOutputSize = {ow, oh};
    if (const u64 issues = ffxVkPortableValidateUpscaleDispatchInfo(&create_info, &info); issues != 0) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 dispatch rejected ({:#x}); AA off", issues);
        failed = true;
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (ffxVkPortableUpscaleContextRecordDispatch(context, &info) != FFX_VK_PORTABLE_OK) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 dispatch failed; AA off");
        failed = true;
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    }
copy_back:
    Barrier(cmd);
    VkImage result = output;
    if (setting_sharpen) {
        // the passes: DLAA's, XeSS's and TAA's own share first (they have no RCAS of their own; their RecordTaa runs one RCAS pass at 0..100%), then one per
        // 100% above
        std::array<float, 5> passes{};
        u32 count = 0;
        if ((LibraryAa() || Chosen() == Kind::Taa) && own > 0.0f) {
            passes[count++] = own;
        }
        for (float extra = wanted - 1.0f; extra > 0.0f && count < passes.size(); extra -= 1.0f) {
            passes[count++] = std::min(extra, 1.0f);
        }
        if (count != 0) {
            const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                                     .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                                                     .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{sharpen_img},
                                                     .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
        }
        vk::ImageView from = output_view, to = sharpen_view;
        for (u32 i = 0; i < count; ++i) {
            RcasPass(cmd, from, to, ow, oh, passes[i]);
            std::swap(from, to);
            result = result == output ? sharpen_img : output;
        }
    }
    // the result replaces the scene colour (B10G11R11: no alpha to keep); both images stay in GENERAL (note 66)
    const vk::ImageBlit region{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                               .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{static_cast<s32>(ow), static_cast<s32>(oh), 1}},
                               .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                               .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{static_cast<s32>(ow), static_cast<s32>(oh), 1}}};
    if (!ldr && !dest) {
        // HDR upscale (RunUpscaleHdr): the result stays where it is; the engine's HDR output pass samples it in place of its render-size result
        kept_view = result == output ? output_view : sharpen_view;
    } else if (!ldr) {
        cmd.blitImage(vk::Image{result}, vk::ImageLayout::eGeneral, dest, vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
    } else {
        // issue 188: encoded into our sRGB image, then copied bit for bit into the enlarge pass's target (it stands in for that pass's output; the
        // interface draws over it next). The sRGB image starts each frame anew (the blit writes all of it)
        const vk::ImageMemoryBarrier2 to_dst{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                             .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{up_srgb},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
        cmd.blitImage(vk::Image{result}, vk::ImageLayout::eGeneral, vk::Image{up_srgb}, vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
        Barrier(cmd);
        const vk::ImageCopy copy{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                 .extent = {ow, oh, 1}};
        cmd.copyImage(vk::Image{up_srgb}, vk::ImageLayout::eGeneral, dest, vk::ImageLayout::eGeneral, copy);
        c_up_runs.fetch_add(1, std::memory_order_relaxed);
    }
    Barrier(cmd);
    // the overlay's upscaler line names what ran, as the normal renderer's line names its upscaler (there DLAA is "DLSS" too)
    TlgOverlay::NoteBackendAa(Chosen() == Kind::Dlaa ? "DLSS" : KindName(Chosen()));
    c_runs.fetch_add(1, std::memory_order_relaxed);
    // one sharpener per frame, as the normal renderer's AA step: a frame sharpened here gets no CAS in the presenter (vkb_postfx.h). Sharpened here: the
    // player's setting drives the passes above, or (TLG_VKB_PICTURE_SETTINGS without s, or no RCAS pipeline) FSR 3.1 / FSR 4 / DLAA use their own at the
    // fixed strength; TAA has none of its own, so then the presenter's CAS sharpens. TLG_VKB_CAS=0: not marked (no CAS then; the old behaviour)
    if (Core::Vkb::PostFx::CasSwitch() && (setting_sharpen || (Chosen() != Kind::Taa && own > 0.0f))) {
        TlgSettings::MarkAaSharpened(AaName());
    }
    return true;
}
} // namespace

std::atomic<u64> c_fg_made{0}, c_fg_presented{0}, c_fg_failed{0};
std::atomic<s64> last_fg_made_ns{0}; ///< steady clock of the last generated frame
void NoteFg(bool made, bool presented, bool failed) {
    (made ? c_fg_made : presented ? c_fg_presented : c_fg_failed).fetch_add(1, std::memory_order_relaxed);
    if (made) {
        last_fg_made_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    }
    (void)failed;
}

namespace {
// F2b G6: the game's motion blur halved while frame generation shows a made-up frame between every two game frames (NVIDIA's DLSS-G guide: the blur
// should cover the shown frame's time, half the game frame's). The engine's RenderDev_UpdateEnvironmentConstants (0x01c92420) computes the blur length
// (bias + strength) * max(cameraBlurScale + 0x268, cameraBlurScale2 + 0x278, dizz2BlurScale + 0x260 * t) from PostProcessSettings into its constant
// block + 0xb00 (vmovss xmm1, 0xb00(r13) at 0x01c92a8b) and uploads the block at its end; the mid hook at 0x01c92a94 halves the stored value. The game
// thread's settings object is left alone. TLG_FG_BLUR_HALF=0: the full blur.
bool BlurHalfSwitch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_FG_BLUR_HALF");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}
std::atomic<u64> c_blur_seen{0}, c_blur_halved{0};
std::atomic<float> last_blur{0.f};
} // namespace

bool FgGenerating() {
    const s64 last = last_fg_made_ns.load(std::memory_order_relaxed);
    return last != 0 && std::chrono::steady_clock::now().time_since_epoch().count() - last < 500'000'000; // a frame made in the last 0.5 s
}

u64 PS4_SYSV_ABI FgMotionBlur(Core::GuestHooks::MidContext* c) {
    c_blur_seen.fetch_add(1, std::memory_order_relaxed);
    float* blur = reinterpret_cast<float*>(c->r13 + 0xb00);
    last_blur.store(*blur, std::memory_order_relaxed);
    if (BlurHalfSwitch() && FgGenerating()) {
        *blur *= 0.5f;
        c_blur_halved.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

void NoteFgHudless(bool used, bool other_buffer) {
    (used ? c_hudless_used : other_buffer ? c_hudless_other_buffer : c_hudless_not_made).fetch_add(1, std::memory_order_relaxed);
}

void NoteFinalQuad(vk::CommandBuffer cmd, vk::Image target) {
    if (!hudless_due || instance == nullptr) {
        return;
    }
    hudless_due = false; // the first final quad after the frame's AA: S25 (a later use of the same shader is not the frame's)
    Input t;
    if (!Facts(target, t) || t.depth) {
        c_hudless_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    static const bool fsr_hudless = [] {
        const char* e = std::getenv("TLG_FSR_FG_HUDLESS");
        return e == nullptr || e[0] != '0';
    }();
    if (!Core::Vkb::DlssGlue::FgWanted() && !fsr_hudless) {
        // TLG_FSR_FG_HUDLESS=0, FSR frame generation: no HUD-less input, only the display buffer this frame goes to (the presenter takes the inputs of the
        // frame it shows)
        std::scoped_lock fg_lock{fg_mutex};
        if (FgSlot& slot = fg_slots[px_index]; slot.serial == fg_serial && slot.serial > fg_taken) {
            slot.inputs.hudless_source = reinterpret_cast<u64>(static_cast<VkImage>(t.image));
            slot.value = std::max(slot.value, Core::Vkb::Stream::RecordingValue());
        }
        return;
    }
    if (!EnsureHudless(t.width, t.height, t.format)) {
        c_hudless_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Core::Vkb::Stream::BreakPass(cmd);
    Barrier(cmd);
    const u32 index = px_index;
    const vk::Image copy{hudless_copies[index]};
    const vk::ImageMemoryBarrier2 to_dst{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = copy,
                                         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
    const vk::ImageCopy region{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                               .extent = {t.width, t.height, 1}};
    cmd.copyImage(t.image, vk::ImageLayout::eGeneral, copy, vk::ImageLayout::eGeneral, region);
    Barrier(cmd);
    std::scoped_lock fg_lock{fg_mutex};
    FgSlot& slot = fg_slots[index];
    if (slot.serial != fg_serial || slot.serial <= fg_taken) {
        c_hudless_failed.fetch_add(1, std::memory_order_relaxed); // the presenter took the frame before its quad was recorded
        return;
    }
    slot.inputs.hudless = copy, slot.inputs.hudless_view = hudless_views[index], slot.inputs.hudless_format = t.format;
    slot.inputs.hudless_width = t.width, slot.inputs.hudless_height = t.height;
    slot.inputs.hudless_source = reinterpret_cast<u64>(static_cast<VkImage>(t.image));
    slot.value = std::max(slot.value, Core::Vkb::Stream::RecordingValue()); // taken only once the copy is done too
    c_hudless_copies.fetch_add(1, std::memory_order_relaxed);
}

bool TakeFgInputs(FgInputs& out, vk::Image display) {
    // the inputs of the frame whose final quad wrote the display buffer shown now: that work is submitted (the presenter reads its picture), and the
    // presenter's global barrier orders it on the one queue. Else the newest finished slot (a menu or movie shows another buffer)
    const u64 submitted = Core::Vkb::Stream::LastValue();
    const u64 done = Core::Vkb::Stream::CompletedValue();
    const u64 shown = reinterpret_cast<u64>(static_cast<VkImage>(display));
    std::scoped_lock lock{fg_mutex};
    const FgSlot* matched = nullptr;
    const FgSlot* best = nullptr;
    for (const FgSlot& slot : fg_slots) {
        if (slot.serial <= fg_taken || slot.value == 0) {
            continue;
        }
        if (shown != 0 && slot.inputs.hudless_source == shown && slot.value <= submitted && (matched == nullptr || slot.serial > matched->serial)) {
            matched = &slot;
        }
        if (slot.value <= done && (best == nullptr || slot.serial > best->serial)) {
            best = &slot;
        }
    }
    const FgSlot* take = matched != nullptr ? matched : best;
    if (take == nullptr) {
        return false;
    }
    (matched != nullptr ? c_fg_take_matched : c_fg_take_finished).fetch_add(1, std::memory_order_relaxed);
    fg_taken = take->serial;
    out = take->inputs;
    return true;
}

SamplerLook LookFor(u32 mrt_mask) {
    SamplerLook look{};
    const auto& settings = TlgSettings::Get();
    if (PicturePart('a')) {
        look.aniso = static_cast<u32>(std::max(0, settings.aniso.load())); // 0, 2, 4, 8 or 16 (tlg_settings.cpp)
    }
    // their Rasterizer::BindResources + TemporalUpscaler::SceneMipBias: a graphics pipeline with 5 or more colour outputs (the scene's material pass)
    // samples with the Lab tab's bias in quarter steps while DLAA or FSR native AA runs. Their bias also has a log2(render / output) term: 0 at native
    // size; issue 188: while the AA upscales (UpscaleNow), that term in quarter steps, rounded (Quality 1280 of 1920: -0.585 -> -0.5)
    // their SceneMipBias is 0 under TAA: no bias then
    const bool scene_pass = std::popcount(mrt_mask & 0xffu) >= 5 && Running() && Chosen() != Kind::Taa;
    if (PicturePart('u') && scene_pass && UpscaleNow()) {
        look.bias_q = static_cast<s32>(std::lround(4.0 * std::log2(static_cast<double>(Sizes().rw) / Sizes().ow)));
    }
    if (PicturePart('b') && scene_pass) {
        look.bias_q += settings.lod_bias.load();
        if (look.bias_q != 0) {
            c_scene_bias_draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return look;
}

static std::string Why(const std::array<std::string, u32(From::Count)>& list, From from) {
    std::scoped_lock lock{handover_mutex};
    return list[u32(from)];
}

nlohmann::json Report() {
    return {{"on", On()},
            {"kind", Chosen() == Kind::Fsr3 ? "fsr3" : Chosen() == Kind::Dlaa ? "dlaa" : Chosen() == Kind::Fsr4 ? "fsr4" : Chosen() == Kind::Taa ? "taa"
                     : Chosen() == Kind::Xess ? "xess" : "off"},
            {"asked", asked},
            {"live", {{"switch", Core::Vkb::DlssGlue::LiveAaSwitch()}, {"switches", c_switches.load()},
                      {"menu", menu_code < 0 ? "" : TlgSettings::UpscalerName(menu_code)}}},
            {"choice", {{"switch", ChoiceSwitch()}, {"faults", c_handover_faults[u32(From::Choice)].load()}, {"fault", Why(handover_fault, From::Choice)}}},
            {"fsr4", {{"switch", Fsr4Switch()}, {"device_supported", instance != nullptr && instance->IsFsr4Int8Supported()},
                      {"rdna4", instance != nullptr && IsRdna4(*instance)}, {"model_missing", c_handover_quiet[u32(From::Fsr4)].load() != 0}, {"runs", c_fsr4_runs.load()},
                      {"faults", c_handover_faults[u32(From::Fsr4)].load()}, {"fault", Why(handover_fault, From::Fsr4)}}},
            {"dlaa", {{"fallback_switch", DlaaFallbackSwitch()}, {"faults", c_handover_faults[u32(From::Dlaa)].load()},
                      {"not_installed", c_handover_quiet[u32(From::Dlaa)].load()}, {"fault", Why(handover_fault, From::Dlaa)}}},
            {"xess", {{"switch", Core::Vkb::XessGlue::Switch()}, {"wanted", Core::Vkb::XessGlue::Wanted()},
                      {"usable", [] { std::string why; return Core::Vkb::XessGlue::Usable(why); }()},
                      {"problem", [] { std::string why; (void)Core::Vkb::XessGlue::Usable(why); return why; }()}, {"runs", c_xess_runs.load()},
                      {"faults", c_handover_faults[u32(From::Xess)].load()}, {"fault", Why(handover_fault, From::Xess)}}},
            {"took_over", [] { std::scoped_lock lock{handover_mutex}; return took_over; }()}, // issue 99: the AA of the last hand-over ("" none, "off")
            {"taa", {{"switch", TaaSwitch()}, {"runs", c_taa_runs.load()}, {"faults", c_handover_faults[u32(From::Taa)].load()},
                     {"fault", Why(handover_fault, From::Taa)},
                     {"camera", false}}}, // no camera for its depth test (the normal renderer finds none in this game either)
            {"size", fmt::format("{}x{}", ctx_w, ctx_h)},
            {"fsr_camera", {{"real", c_fsr_camera_real.load()}, {"standin", c_fsr_camera_standin.load()}}},
            {"upscale", {{"switch", UpscaleSwitch()}, {"session", Sizes().session}, {"render", fmt::format("{}x{}", Sizes().rw, Sizes().rh)},
                         {"output", fmt::format("{}x{}", Sizes().ow, Sizes().oh)}, {"now", UpscaleNow()}, {"context_output", fmt::format("{}x{}", ctx_ow, ctx_oh)},
                         {"runs", c_up_runs.load()}, {"draws_replaced", c_up_replaced.load()}, {"unusable", c_up_unusable.load()}, {"hdr_runs", c_up_hdr_runs.load()}, {"hdr_unusable", c_up_hdr_unusable.load()},
                         {"hdr_ui_frames", c_ui_frames.load()}, {"hdr_ui_draws", c_ui_draws.load()},
                         {"enlarge_without_scene_frame", c_up_no_frame.load()}, {"enlarge_aa_not_upscaling", c_up_not_now.load()},
                         {"hdr_order_waits", c_up_waits.load()}, {"hdr_on_runner", c_up_on_runner.load()}, {"inputs_dropped", c_up_dropped.load()}}},
            {"motion_passes", c_motion_passes.load()},
            {"runs", c_runs.load()},
            {"combines_without_inputs", c_no_inputs.load()},
            {"hdr_ui_enlarge", {{"switch", HdrUiEnlargeSwitch()}, {"frames", c_ui_plain.load()}, {"refused_image", c_ui_plain_failed[0].load()},
                                {"refused_format", c_ui_plain_failed[1].load()}, {"refused_output_image", c_ui_plain_failed[2].load()},
                                {"refused_output_size", c_ui_plain_failed[3].load()}, {"interface_frames_used", c_ui_used.load()},
                                {"interface_frames_unused", c_ui_unused.load()}, {"hdr_output_passes", hdr_out_passes.load()},
                                {"game_hdr", game_hdr.load()}, {"interface_draws_left_small", c_ui_left_small.load()},
                                {"interface_draws_lost_no_depth", c_ui_no_depth.load()}}}, // issue 347
            {"unusable", c_unusable.load()},
            {"failed", c_failed.load()},
            {"history_resets", c_resets.load()},
            {"history_resets_camera_cut", c_cut_resets.load()},
            {"jitter", JitterWanted()},
            {"jittered_draws", c_jittered.load()},
            {"jittered_mesh_redraws", c_jittered_meshes.load()},
            {"scene_depth_notes_on_workers", c_depth_notes_on_workers.load()},
            {"mesh_key_index_data", MeshKeySwitch()}, // issue 54
            {"picture_settings", {{"fallback_fsr3", PicturePart('f')}, {"sharpening", PicturePart('s')}, {"upscale_bias", PicturePart('u')}, {"scene_bias", PicturePart('b')}, {"aniso", PicturePart('a')},
                                  {"rcas_passes", c_rcas_passes.load()}, {"rcas_broken", rcas_broken}, {"sharpness_env_ignored", sharpness_env_noted.load()},
                                  {"scene_bias_draws", c_scene_bias_draws.load()}}},
            {"game_smaa", {{"row_off_switch", SmaaRowOffSwitch()}, {"drawn", c_smaa_drawn.load()}, {"cleared_for_our_aa", c_smaa_cleared_aa.load()},
                           {"cleared_row_off", c_smaa_cleared_row_off.load()}}},
            {"frame_generation", {{"made", c_fg_made.load()}, {"presented", c_fg_presented.load()}, {"failed", c_fg_failed.load()}, {"without_aa", c_fg_only_runs.load()}, {"runs_without_sky", c_runs_without_sky.load()},
                                  {"motion_writes", c_motion_writes.load()}, {"learned_images_gone", c_learned_gone.load()},
                                  {"taken_matched", c_fg_take_matched.load()}, {"taken_finished", c_fg_take_finished.load()},
                                  {"motion_blur", {{"switch", BlurHalfSwitch()}, {"seen", c_blur_seen.load()}, {"halved", c_blur_halved.load()}, {"last", last_blur.load()}}},
                                  {"camera", FgCamera::Report()}, {"reflex", VkbVulkan::Reflex::Report()},
                                  {"hudless", {{"copies", c_hudless_copies.load()}, {"failed", c_hudless_failed.load()}, {"used", c_hudless_used.load()},
                                               {"other_buffer", c_hudless_other_buffer.load()}, {"not_made", c_hudless_not_made.load()}}}}}};
}

} // namespace Core::Vkb::Aa
