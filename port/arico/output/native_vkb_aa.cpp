// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/native_vkb_aa.h"
#include "arico/output/native_vkb_aa_session.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <vk_mem_alloc.h>

#include "arico/diag/switch_reader.h"
#include "base/log.h"
#include "arico/output/native_vkb_dlss_glue.h"
#include "arico/vk/vk_queue_lock.h"
#include "arico/vk/frame_work.h"
#include "arico/output/native_vkb_xess_glue.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/vk/ray_guides.h"
#include "arico/output/output_barrier.h"
#include "arico/output/vkb_fsr3.h"
#include "arico/output/vkb_rcas.h"
#include "arico/output/vkb_taa.h"
#include "arico/vk/vk_context.h"
#include "arico/output/menu_layer.h"
#include "arico/output/native_vkb_postfx.h" // CasSwitch: the presenter's CAS skips frames the AA step sharpened
#include "platform/settings/tlg_settings.h"

namespace Core::Vkb::Aa {
using Output::Barrier;

const Core::Vk::Context* instance = nullptr;

/// Every queue must be left alone meanwhile (Vulkan), so the backend's recording and upload threads wait at the queue lock, as the
/// presenter's swapchain recreate does (a wait without it lost the device, owner play 2026-11-16)
void IdleDevice(vk::Device device) {
    std::scoped_lock queue_lock{Core::Vk::queue_mutex};
    (void)device.waitIdle();
}

bool Facts(vk::Image image, Input& out) {
    out.image = image;
    return image && Core::Vkb::ImageFacts(image, out.format, out.width, out.height, out.depth);
}

vk::ImageView ViewOf(VkImage image, vk::Format format, vk::ImageAspectFlags aspect) {
    const auto [r, view] = instance->GetDevice().createImageView(
        {.image = vk::Image{image}, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = {aspect, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        return {};
    }
    Core::Vkb::RetireView(view);
    return view;
}

const char* KindName(Kind k) {
    return k == Kind::Fsr3 ? "FSR 3.1" : k == Kind::Dlaa ? "DLAA" : k == Kind::Fsr4 ? "FSR 4" : k == Kind::Taa ? "TAA" : k == Kind::Xess ? "XeSS" : "off";
}

bool PicturePart(char part) {
    static const std::string parts = [] {
        const std::string v{Core::Diag::Text("TLG_VKB_PICTURE_SETTINGS", "")};
        // The scene texture bias is off by default, both parts: u (upscale term, log2(render / output), -0.5 at 2560 of 3840) and b (the Lab
        // tab's extra bias, default -1.00). Any negative bias on the scene pass makes the boy's hair and Trico's fur sparkle with white dots
        // while the camera orbits (s11_ColumnCorridor _050_CC_diving_01_001, hair dots per frame: -0.5 = 31, 0 = 1, +0.5 = 2.5).
        return v.empty() ? std::string("fsa") : v == "1" ? std::string("fsuba") : v == "0" ? std::string() : v;
    }();
    return parts.find(part) != std::string::npos;
}

namespace {

/// The AA in use (recording thread writes, any thread reads): decided in Init from TLG_VKB_AA; an AA that cannot run hands over to the next
/// (HandOver: DLAA to FSR 4 or FSR 3.1; FSR 4, TAA to FSR 3.1)
std::atomic<Kind> active{Kind::Off};
const char* asked = ""; ///< TLG_VKB_AA as given (report)

} // namespace

Kind Chosen() {
    return active.load(std::memory_order_relaxed);
}

namespace {
/// The fresh-launch default's "RDNA 4 card" (owner, pull request 51: "FSR 4 on an RDNA 4 card (RX 9000)"): an AMD device in the PCI device range 0x75xx,
/// the range of the RDNA 4 chips (Navi 48: 0x7550, 0x7551; Navi 44: 0x7590); RDNA 3 is 0x74xx, RDNA 2 0x73xx. Asked once, from the device's own properties.
bool IsRdna4(const Core::Vk::Context& inst) {
    return inst.GetVendorID() == 0x1002 && (inst.GetDeviceID() & 0xff00u) == 0x7500u;
}

/// TLG_VKB_AA_CHOICE=0: the old way (a choice the engine has no AA for, taa or an unknown value, is AA off without a line).
bool ChoiceSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_AA_CHOICE", true);
    return on;
}

constexpr std::array<const char*, u32(From::Count)> from_names{"the anti-aliasing choice", "DLAA", "FSR 4", "TAA", "XeSS"};
std::array<std::atomic<u64>, u32(From::Count)> c_handover_faults{}, c_handover_quiet{};
std::mutex handover_mutex;
std::array<std::string, u32(From::Count)> handover_fault, handover_quiet; ///< the last reason per kind, fault or quiet (report; under handover_mutex)
std::string handover_line;                 ///< the steps since the last AA was made (under handover_mutex)
bool handover_line_fault = false;          ///< one of them was a fault (under handover_mutex)
std::string took_over;                     ///< the AA that took over last (report; under handover_mutex)
std::atomic<bool> handover_due{false};     ///< a hand-over waits for its line (EnsureContext, or BeforeCombine when nothing could be made)

} // namespace

Kind HandOver(From from, const Core::Vk::Context& inst, const std::string& why, bool fault) {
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

namespace {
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
        Core::Output::Menu().Notice(notice, 15.0f);
    } else {
        LOG_INFO(Render_Vulkan, "vkb aa: {}", text);
    }
    handover_line.clear();
    handover_line_fault = false;
}

/// TLG_VKB_AA: fsr3 (or 1), fsr4, dlaa, off, taa, xess, auto (the launcher on a fresh launch: the player chose nothing). The launcher passes every choice the game's
/// own settings can hold (tlg_run.backend_aa_env, the rule of TlgSettings::Load). The owner's rules (pull request 51): a choice is used as is (DLAA that
/// cannot run is FSR 4 where the card runs it, else FSR 3.1: HandOver, issue 99); the fresh-launch default is DLSS if present, else FSR 4 on an RDNA 4 card, else FSR 3.1; never without AA, so a
/// choice this engine has no AA for (an unknown value; taa with TLG_VKB_TAA=0) is a fault and FSR 3.1 runs. Not set at all (a tool that starts the engine without the
/// launcher): off, with an info line. TLG_VKB_FSR4=0: the old way for FSR 4 (fsr4 runs as FSR 3.1, auto as dlaa); TLG_VKB_AA_CHOICE=0: the old way for
/// taa and unknown values (off, no line).
Kind Resolve(const Core::Vk::Context& inst) {
    const char* e = Core::Diag::Raw("TLG_VKB_AA");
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
            // the Classic Engine's rule (TlgSettings::ConfigureDlssSupport): DLAA without DLSS is FSR 3.1 native AA, on every machine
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
            return Kind::Taa; // issue 57: the Classic Engine's TAA (its taa.comp), native size
        }
        return HandOver(From::Choice, inst, "TAA was chosen, but Arico Engine has no TAA yet (TLG_VKB_TAA=0)", true); // the old way
    }
    return HandOver(From::Choice, inst, fmt::format("anti-aliasing '{}' is not a choice Arico Engine knows", v), true);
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

/// TLG_VKB_AA_OTHER_OFF=1: a menu choice the engine has no AA for runs without AA (the behaviour before the hand-over)
bool OtherChoiceOff() {
    static const bool on = Core::Diag::On("TLG_VKB_AA_OTHER_OFF", false, Core::Diag::Off::NotOne);
    return on;
}

/// A menu choice to the engine's AA, the rules of Resolve
Kind MenuKind(int code, const Core::Vk::Context& inst) {
    switch (code) {
    case TlgSettings::UpscalerDlss:
        if (Core::Vkb::DlssGlue::Wanted()) {
            return DlaaOrFallback(inst);
        }
        return HandOver(From::Dlaa, inst, "tlg_dlss.dll / nvngx_dlss.dll are not next to the executable", false);
    case TlgSettings::UpscalerFsr4:
        return Fsr4Switch() ? Kind::Fsr4 : Kind::Fsr3;
    case TlgSettings::UpscalerTaa:
        return TaaSwitch() ? Kind::Taa : HandOver(From::Choice, inst, "TAA was chosen, but Arico Engine has no TAA yet (TLG_VKB_TAA=0)", true);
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
        // a choice Arico Engine has no AA for (a code added later) is handed over like TAA: "the game is never left without AA"
        // (pull request 51). TLG_VKB_AA_OTHER_OFF=1: such a choice runs without AA, as before.
        if (OtherChoiceOff()) {
            return Kind::Off;
        }
        const std::string name = fmt::format("anti-aliasing choice {}", code);
        return HandOver(From::Choice, inst, fmt::format("{} was chosen, but Arico Engine has no {} yet", name, name), true);
    }
}

/// The newest motion pass's attachments (recording threads, under `mutex`)
std::mutex mutex;
Input scene, motion, depth;
u64 inputs_serial = 0, used_serial = 0;
// F2b: the frame without a sky draw (see MotionImageHandle): the learned motion image and when a pass last wrote it
std::atomic<u64> motion_handle{0};
std::atomic<s64> last_motion_write_ns{0};
std::atomic<u64> c_motion_writes{0}, c_runs_without_sky{0}, c_learned_gone{0};

std::atomic<bool> sharpness_env_noted{}; ///< issue 42: TLG_VKB_AA_SHARPNESS was set while the Sharpening setting applies (noted once)
u32 ctx_w = 0, ctx_h = 0;
u32 ctx_ow = 0, ctx_oh = 0; ///< issue 188: the output size (the render size ctx_w x ctx_h when the AA runs at the combine)
bool ctx_ldr = false;       ///< issue 188: made for the game's finished (tonemapped, 8-bit) frame at its enlarge pass, not the HDR scene colour
VkImage output = VK_NULL_HANDLE;
VmaAllocation output_alloc = nullptr;
vk::ImageView output_view{};
u64 frame_id = 0;
std::chrono::steady_clock::time_point last_run{};
bool failed = false;
std::atomic<u64> c_motion_passes{0}, c_runs{0}, c_no_inputs{0}, c_unusable{0}, c_failed{0}, c_resets{0}, c_cut_resets{0};
std::atomic<u64> c_scene_bias_draws{0};

// Issue 188: the upscale result in 8-bit sRGB, and the game's finished frame copied into an sRGB image of ours (MakeUpscaleSrgb)
VkImage up_srgb = VK_NULL_HANDLE, up_in = VK_NULL_HANDLE;
VmaAllocation up_srgb_alloc = nullptr, up_in_alloc = nullptr;
vk::ImageUsageFlags UsageOf(const Input& in) {
    // the rule our images are made with (native_vkb_objects.cpp): transfer and sampled, plus the attachment use these targets have
    return vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled |
           (in.depth ? vk::ImageUsageFlagBits::eDepthStencilAttachment : vk::ImageUsageFlagBits::eColorAttachment);
}

} // namespace

void DestroyContext() {
    // every image below may still be in use by frames already sent (the output and TAA's histories too: second read of issue 57)
    if (Output::Fsr3::Ready() || Fsr4Made() || output != VK_NULL_HANDLE || Output::Taa::Ready()) {
        IdleDevice(instance->GetDevice());
    }
    DestroyFsr();
    Output::Taa::Destroy(*instance);
    if (output != VK_NULL_HANDLE) {
        if (output_view) {
            instance->GetDevice().destroyImageView(output_view);
            output_view = vk::ImageView{};
        }
        vmaDestroyImage(instance->GetAllocator(), output, output_alloc);
        output = VK_NULL_HANDLE, output_alloc = nullptr;
    }
    Output::Rcas::DestroyImage(*instance);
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

namespace {
/// Issue 188: the upscale's images in the game's 8-bit encoding. Input (`w` x `h`): the game's finished frame copied bit for bit into an sRGB image, so the AA
/// reads it in linear light (the Classic Engine's RunGameUpscale read it through an sRGB view; a copy needs no other-format view of the game's image, which a target made
/// without MUTABLE_FORMAT does not allow). Result (`ow` x `oh`): the AA's linear output blitted in (the encoding, once, as its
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

const char* AaName() {
    return Chosen() == Kind::Fsr4 ? "FSR 4" : Chosen() == Kind::Taa ? "TAA" : Chosen() == Kind::Dlaa ? "DLAA" : Chosen() == Kind::Xess ? "XeSS" : "FSR 3.1";
}

/// `w` x `h`: the render size; `ow` x `oh`: the output size (the same at the combine); `ldr`: the input is the game's finished 8-bit frame (issue 188 upscale)
bool EnsureContext(u32 w, u32 h, u32 ow, u32 oh, bool ldr) {
    if ((Output::Fsr3::Ready() || (LibraryAa() && output != VK_NULL_HANDLE) || (Chosen() == Kind::Fsr4 && Fsr4Made()) ||
         (Chosen() == Kind::Taa && Output::Taa::Ready())) && ctx_w == w && ctx_h == h && ctx_ow == ow && ctx_oh == oh && ctx_ldr == ldr) {
        HandOverLine(AaName(), ldr); // a hand-over to an AA that already exists (none today) still gets its line
        return true;
    }
    DestroyContext();
    if (Chosen() == Kind::Fsr4) {
        CreateFsr4(ow, oh);
    }
    if (Chosen() == Kind::Taa) {
        CreateTaa(w, h);
    }
    // DLAA (DlssGlue), XeSS (XessGlue), FSR 4 (native_vkb_fsr4) and TAA (above) have their own; only the output image is shared
    if (!LibraryAa() && Chosen() != Kind::Fsr4 && Chosen() != Kind::Taa && !Output::Fsr3::Create(*instance, w, h, ow, oh, !ldr)) {
        return false;
    }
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
        Output::Fsr3::Destroy();
        return false;
    }
    output_view = instance->GetDevice().createImageView({.image = vk::Image{output}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR16G16B16A16Sfloat,
                                                         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    if (PicturePart('s')) { // issue 42: the second image of the RCAS passes (same format and use as the output)
        if (!Output::Rcas::CreateImage(*instance, ow, oh)) {
            LOG_ERROR(Render_Vulkan, "vkb aa: sharpening image failed");
            DestroyContext();
            return false;
        }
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

} // namespace

void Init(const Core::Vk::Context& instance_) {
    instance = &instance_;
    active.store(Resolve(instance_), std::memory_order_relaxed);
    if (Core::Vkb::DlssGlue::LiveAaSwitch()) {
        // the in-game menu greys out what the card cannot run; only the Classic Engine set these at first, so
        // DLAA and FSR 4 were greyed out here. One FSR 4 here: both FSR 4 rows run it.
        const bool fsr4 = Fsr4Switch() && instance_.IsFsr4Int8Supported();
        TlgSettings::ConfigureUpscalerSupport(fsr4);
        std::string why;
        const bool dlss = Core::Vkb::DlssGlue::Usable(why);
        TlgSettings::ConfigureDlssSupport(dlss, dlss ? nullptr : why.c_str());
        if (Core::Vkb::DlssGlue::LiveFgSwitch()) {
            TlgSettings::ConfigureDlssFgSupport(dlss && Core::Vkb::DlssGlue::FgSupported()); // F2b G5: the menu's DLSS frame generation
        }
        menu_code = MenuCode(); // the start value is not a switch
        if (asked[0] == '\0') {
            // TLG_VKB_AA not set (started without the launcher): the menu shows the tlg.ini choice, so run that choice, else the menu says
            // DLAA while the engine runs off until the row is changed by hand
            active.store(MenuKind(menu_code, instance_), std::memory_order_relaxed);
            LOG_INFO(Render_Vulkan, "vkb aa: TLG_VKB_AA not set: the in-game menu's choice ({}) runs", KindName(active.load()));
        }
#ifdef _WIN32
        // XeSS (Windows): the menu greys XeSS out from this check and tlg.ini keeps it for the launcher (xess_supported), as the Classic Engine did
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

namespace {
bool UpscaleSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_UPSCALE", true);
    return on;
}
/// The upscale gave up for this run (UpscaleMissed: UpMissLimit game frames in a row it could not use): from then on the AA runs at the render size and the game's
/// own pass enlarges, as their engine_failed falls back to the native AA (OnDispatch). Without it a frame whose upscale fails keeps the jitter and the cleared
/// SMAA with nothing resolving them: a shimmering picture
std::atomic<bool> up_off{false};
std::atomic<u32> up_misses{0};
} // namespace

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

bool UpscaleNow() {
    const Kind k = Chosen();
    return Sizes().session && !up_off.load(std::memory_order_relaxed) && (k == Kind::Dlaa || k == Kind::Xess || k == Kind::Fsr3 || k == Kind::Fsr4);
}

namespace {
/// The combines' inputs, oldest first (under `mutex`). The recording threads record submissions side by side, so a later frame's combine can be stored
/// before an earlier frame's enlarge or HDR menu text takes its own: each one takes the newest combine of its own submission or an earlier one.
std::vector<Pending> up_pending;
constexpr size_t kPendingKeep = 8;
std::atomic<u64> c_up_dropped{0}; ///< inputs never taken
void PushPending(Pending p) { // under `mutex`
    const auto at = std::upper_bound(up_pending.begin(), up_pending.end(), p.value, [](u64 v, const Pending& e) { return v < e.value; });
    up_pending.insert(at, std::move(p));
    if (up_pending.size() > kPendingKeep) {
        up_pending.erase(up_pending.begin());
        c_up_dropped.fetch_add(1, std::memory_order_relaxed);
    }
}
} // namespace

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

namespace {
std::atomic<u64> c_up_runs{0}, c_up_replaced{0}, c_up_unusable{0}, c_up_no_frame{0}, c_up_not_now{0};
bool Rgba8(vk::Format f) {
    return f == vk::Format::eR8G8B8A8Unorm || f == vk::Format::eR8G8B8A8Srgb;
}
} // namespace

bool Running() {
    return On() && !failed && c_runs.load(std::memory_order_relaxed) != 0;
}

bool FgInputsWanted() {
    return On() || Core::Vkb::DlssGlue::AnyFgWanted();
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

bool UpscaleReady(const Pending& p) {
    if (!On() || instance == nullptr || failed || !UpscaleNow()) {
        // the AA does not upscale (Built-in = AA off, TAA, a failed AA, or switched so since the combine): the game's own pass enlarges, as in the Classic Engine
        c_up_not_now.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!p.valid) {
        c_up_no_frame.fetch_add(1, std::memory_order_relaxed); // no scene frame before it (menus, loading, movies): the game's own pass, as in the Classic Engine
        return false;
    }
    return true;
}

bool UpscaleMissed() {
    return up_misses.fetch_add(1, std::memory_order_relaxed) + 1 >= UpMissLimit && !up_off.exchange(true, std::memory_order_relaxed);
}

void UpscaleWorked() {
    up_misses.store(0, std::memory_order_relaxed);
}

bool RunUpscale(vk::CommandBuffer cmd, std::span<const vk::Image> reads, vk::Image target) {
    Pending p = TakePending(Core::Vk::FrameWork::RecordingValue());
    if (!UpscaleReady(p)) {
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
        if (UpscaleMissed()) {
            LOG_WARNING(Render_Vulkan, "vkb aa: upscaling off for this run after {} unusable frames in a row: the AA runs at the render size, the game's pass "
                        "enlarges", UpMissLimit);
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
    // The real sizes, not the image extents: the game's targets are allocated aligned (a 1916x1078 scene in a 1916x1080 target, and the
    // launcher's render sizes are only rounded to even), so the extents can hold rows that are not picture. The scene covers the top-left render size; the
    // enlarge pass fills the output size of its target.
    const UpscaleSizes& z = Sizes();
    c.width = std::min(c.width, z.rw), c.height = std::min(c.height, z.rh);
    const u32 ow = std::min(t.width, z.ow), oh = std::min(t.height, z.oh);
    if (ow < c.width || oh < c.height) {
        return miss("output smaller than the frame");
    }
    Core::Vk::FrameWork::BreakPass(cmd);
    Barrier(cmd);
    if (!Record(cmd, c, p.motion, p.depth, ow, oh, true, target, p.jitter, p.cut, std::move(p.camera))) {
        return false; // the AA could not be made: `failed` (Record), the AA is off as for a failed native AA
    }
    UpscaleWorked();
    c_up_replaced.fetch_add(1, std::memory_order_relaxed);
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
                     .value = Core::Vk::FrameWork::RecordingValue()});
        return;
    }
    (void)Record(cmd, s, m, d, w, h, false, s.image, jitter, camera_cut, std::move(fg_camera));
}

bool Record(vk::CommandBuffer cmd, const Input& frame, const Input& m, const Input& d, u32 ow, u32 oh, bool ldr, vk::Image dest, std::array<float, 2> jitter,
            bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera, vk::ImageView* kept) {
    const u32 w = frame.width, h = frame.height;
    if (Chosen() == Kind::Fsr3 || Chosen() == Kind::Fsr4) {
        CountFsrCamera(fg_camera != nullptr); // for FSR's camera (Output::LensOf); the old stand-ins when none was read
    }
    // the 8-bit frame is gamma encoded: read as sRGB the AA works in linear light, and the result is encoded once on the way back (the Classic Engine's RunGameUpscale:
    // "read it through an sRGB view so the upscaler works in linear light"); here through our sRGB copy of it (MakeUpscaleSrgb)
    const vk::Format cfmt = ldr ? vk::Format::eR8G8B8A8Srgb : frame.format;
    Input s = frame;
    DropOtherDepthCopies(d.format);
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
    // the motion in render pixels, previous - current: what DLSS, XeSS, FSR 4 and TAA read (the Classic Engine gave XeSS, FSR 4 and TAA the same as
    // DLSS: its RecordGameMotion, mode 2 without a camera), and frame generation
    const bool want_px = LibraryAa() || Chosen() == Kind::Fsr4 || Chosen() == Kind::Taa || Core::Vkb::DlssGlue::AnyFgWanted();
    if (!context_ok || (want_px && !EnsureMotionPx(w, h)) || (Core::Vkb::DlssGlue::AnyFgWanted() && !EnsureDepthCopies(w, h, d.format))) {
        HandOverLine(nullptr); // a hand-over waiting for an AA that could not be made
        failed = true;
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    float frame_ms = std::chrono::duration<float, std::milli>(now - last_run).count();
    // fresh history after a gap (menu, load) or on the engine's camera cut (the frame the engine clears its own TAA history in)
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

    static const float sharpness = Core::Diag::IsSet("TLG_VKB_AA_SHARPNESS") ? static_cast<float>(Core::Diag::Float("TLG_VKB_AA_SHARPNESS", 0.0)) : 0.5f;
    // issue 42 (part s): the player's Sharpening setting, read each frame (the menu changes it live), as in the Classic Engine: 0..100% is the AA's own
    // RCAS (FSR 3.1's; DLAA has none, so one RCAS pass stands in), every 100% above adds one RCAS pass, the last one partial (its ExtraSharpen)
    const bool setting_sharpen = PicturePart('s') && Output::Rcas::Ready(*instance);
    const auto& settings = TlgSettings::Get();
    const float wanted = !setting_sharpen ? std::min(std::max(sharpness, 0.0f), 1.0f) : settings.sharpen ? std::clamp(settings.sharpness.load(), 0.0f, 4.0f) : 0.0f;
    const float own = std::min(wanted, 1.0f); ///< the AA's own share
    static const bool sharpness_env_set = Core::Diag::IsSet("TLG_VKB_AA_SHARPNESS");
    if (setting_sharpen && sharpness_env_set && !sharpness_env_noted.exchange(true, std::memory_order_relaxed)) {
        // rule 5: the old value is not swapped silently (also in the report: picture_settings.sharpness_env_ignored)
        LOG_INFO(Render_Vulkan, "vkb aa: TLG_VKB_AA_SHARPNESS is not used: the player's Sharpening setting applies (TLG_VKB_PICTURE_SETTINGS part s)");
    }
    if (want_px) {
        ConvertMotion(cmd, m, w, h);
        if (Core::Vkb::DlssGlue::AnyFgWanted()) { // F2: this frame's depth (our copy) and motion for the presenter's frame generation
            FillFgSlot(cmd, d, w, h, jitter, reset, fg_camera);
        }
    }
    // what this frame's anti-aliasing reads and writes
    Output::Frame out{
        // (the upscale's input is our sRGB copy: transfer and sampled use only, MakeUpscaleSrgb)
        .color = {.image = s.image, .format = cfmt, .aspect = vk::ImageAspectFlagBits::eColor, .width = w, .height = h,
                  .usage = ldr ? vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled : UsageOf(s)},
        .depth = {.image = d.image, .format = d.format, .aspect = vk::ImageAspectFlagBits::eDepth, .width = w, .height = h, .usage = UsageOf(d)},
        .motion_uv = {.image = m.image, .format = m.format, .aspect = vk::ImageAspectFlagBits::eColor, .width = w, .height = h, .usage = UsageOf(m)},
        .motion = MotionPx(w, h),
        .output = {.image = vk::Image{output}, .view = output_view, .format = vk::Format::eR16G16B16A16Sfloat, .aspect = vk::ImageAspectFlagBits::eColor,
                   .width = ow, .height = oh,
                   .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc},
        .jitter = jitter,
        .reset = reset,
        .hdr = !ldr,
        .color_linear = true,
        .frame_ms = frame_ms,
        .sharpness = own,
        .camera = std::move(fg_camera),
    };
    if (LibraryAa() || Chosen() == Kind::Taa) { // read through views; FSR 3.1 and FSR 4 make their own
        out.color.view = ViewOf(s.image, cfmt, vk::ImageAspectFlagBits::eColor);
        out.depth.view = ViewOf(d.image, d.format, vk::ImageAspectFlagBits::eDepth);
    }
    ++frame_id; // the history counter every AA shares (a reset only after a gap)
    RunResult run{};
    switch (Chosen()) {
    case Kind::Fsr4:
        run = RunFsr4(cmd, out);
        break;
    case Kind::Taa:
        run = RunTaa(cmd, out);
        break;
    case Kind::Dlaa: {
        Output::Frame dlss = out;
        if (out.hdr && Core::Vkb::DlssGlue::ReconstructAvailable()) {
            Core::Vk::RayGuides::Ask();
            const auto guides = Core::Vk::RayGuides::Take();
            if (guides && guides->albedo.width == w && guides->albedo.height == h) {
                const auto given = [](const Core::Vk::RayTools::Picture& p, vk::Format format) {
                    return Output::Image{.image = p.image, .view = p.view, .format = format, .aspect = vk::ImageAspectFlagBits::eColor, .width = p.width, .height = p.height};
                };
                dlss.albedo = given(guides->albedo, Core::Vk::RayGuides::ColourFormat);
                dlss.shine = given(guides->shine, Core::Vk::RayGuides::ColourFormat);
                dlss.normal = given(guides->normal, Core::Vk::RayGuides::NormalFormat);
            }
        }
        dlss.sharpness = setting_sharpen ? 0.0f : own; // the RCAS passes below sharpen instead
        run = RunDlaa(cmd, dlss);
        break;
    }
    case Kind::Xess:
        run = RunXess(cmd, out);
        break;
    default:
        run = RunFsr3(cmd, out);
        break;
    }
    if (run == RunResult::Failed) {
        failed = true;
        c_failed.fetch_add(1, std::memory_order_relaxed);
    }
    if (run != RunResult::Ran) {
        return false;
    }
    Barrier(cmd);
    Output::Image result = out.output;
    if (setting_sharpen) {
        // the passes: DLAA's, XeSS's and TAA's own share first (they have no RCAS of their own; the Classic Engine's RecordTaa ran one RCAS pass at 0..100%), then one per
        // 100% above
        std::array<float, 5> passes{};
        u32 count = 0;
        if ((LibraryAa() || Chosen() == Kind::Taa) && own > 0.0f) {
            passes[count++] = own;
        }
        for (float extra = wanted - 1.0f; extra > 0.0f && count < passes.size(); extra -= 1.0f) {
            passes[count++] = std::min(extra, 1.0f);
        }
        result = Output::Rcas::Record(cmd, out, std::span{passes}.first(count));
    }
    // the result replaces the scene colour (B10G11R11: no alpha to keep); both images stay in GENERAL
    const vk::ImageBlit region{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                               .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{static_cast<s32>(ow), static_cast<s32>(oh), 1}},
                               .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                               .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{static_cast<s32>(ow), static_cast<s32>(oh), 1}}};
    if (!ldr && !dest) {
        // HDR upscale (RunUpscaleHdr): the result stays where it is; the engine's HDR output pass samples it in place of its render-size result
        if (kept != nullptr) {
            *kept = result.view;
        }
    } else if (!ldr) {
        cmd.blitImage(result.image, vk::ImageLayout::eGeneral, dest, vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
    } else {
        // issue 188: encoded into our sRGB image, then copied bit for bit into the enlarge pass's target (it stands in for that pass's output; the
        // interface draws over it next). The sRGB image starts each frame anew (the blit writes all of it)
        const vk::ImageMemoryBarrier2 to_dst{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                             .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{up_srgb},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
        cmd.blitImage(result.image, vk::ImageLayout::eGeneral, vk::Image{up_srgb}, vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
        Barrier(cmd);
        const vk::ImageCopy copy{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                 .extent = {ow, oh, 1}};
        cmd.copyImage(vk::Image{up_srgb}, vk::ImageLayout::eGeneral, dest, vk::ImageLayout::eGeneral, copy);
        c_up_runs.fetch_add(1, std::memory_order_relaxed);
    }
    Barrier(cmd);
    // the overlay's upscaler line names what ran, as the Classic Engine's line named its upscaler (there DLAA was "DLSS" too)
    Core::Output::Menu().NoteBackendAa(Chosen() == Kind::Dlaa ? "DLSS" : KindName(Chosen()));
    c_runs.fetch_add(1, std::memory_order_relaxed);
    // one sharpener per frame, as in the Classic Engine's AA step: a frame sharpened here gets no CAS in the presenter (vkb_postfx.h). Sharpened here: the
    // player's setting drives the passes above, or (TLG_VKB_PICTURE_SETTINGS without s, or no RCAS pipeline) FSR 3.1 / FSR 4 / DLAA use their own at the
    // fixed strength; TAA has none of its own, so then the presenter's CAS sharpens. TLG_VKB_CAS=0: not marked (no CAS then; the old behaviour)
    if (Core::Vkb::PostFx::CasSwitch() && (setting_sharpen || (Chosen() != Kind::Taa && own > 0.0f))) {
        TlgSettings::MarkAaSharpened(AaName());
    }
    return true;
}

SamplerLook LookFor(u32 mrt_mask) {
    SamplerLook look{};
    const auto& settings = TlgSettings::Get();
    if (PicturePart('a')) {
        look.aniso = static_cast<u32>(std::max(0, settings.aniso.load())); // 0, 2, 4, 8 or 16 (tlg_settings.cpp)
    }
    // as the Classic Engine's Rasterizer::BindResources + TemporalUpscaler::SceneMipBias: a graphics pipeline with 5 or more colour outputs (the scene's material pass)
    // samples with the Lab tab's bias in quarter steps while DLAA or FSR native AA runs. Its bias also had a log2(render / output) term: 0 at native
    // size; issue 188: while the AA upscales (UpscaleNow), that term in quarter steps, rounded (Quality 1280 of 1920: -0.585 -> -0.5)
    // its SceneMipBias was 0 under TAA: no bias then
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
    nlohmann::json report{
            {"on", On()},
            {"kind", Chosen() == Kind::Fsr3 ? "fsr3" : Chosen() == Kind::Dlaa ? "dlaa" : Chosen() == Kind::Fsr4 ? "fsr4" : Chosen() == Kind::Taa ? "taa"
                     : Chosen() == Kind::Xess ? "xess" : "off"},
            {"asked", asked},
            {"live", {{"switch", Core::Vkb::DlssGlue::LiveAaSwitch()}, {"switches", c_switches.load()},
                      {"menu", menu_code < 0 ? "" : TlgSettings::UpscalerName(menu_code)}}},
            {"choice", {{"switch", ChoiceSwitch()}, {"faults", c_handover_faults[u32(From::Choice)].load()}, {"fault", Why(handover_fault, From::Choice)}}},
            {"fsr4", {{"switch", Fsr4Switch()}, {"device_supported", instance != nullptr && instance->IsFsr4Int8Supported()},
                      {"rdna4", instance != nullptr && IsRdna4(*instance)}, {"model_missing", c_handover_quiet[u32(From::Fsr4)].load() != 0}, {"runs", Fsr4Runs()},
                      {"faults", c_handover_faults[u32(From::Fsr4)].load()}, {"fault", Why(handover_fault, From::Fsr4)}}},
            {"dlaa", {{"fallback_switch", DlaaFallbackSwitch()}, {"faults", c_handover_faults[u32(From::Dlaa)].load()},
                      {"not_installed", c_handover_quiet[u32(From::Dlaa)].load()}, {"fault", Why(handover_fault, From::Dlaa)}}},
            {"xess", {{"switch", Core::Vkb::XessGlue::Switch()}, {"wanted", Core::Vkb::XessGlue::Wanted()},
                      {"usable", [] { std::string why; return Core::Vkb::XessGlue::Usable(why); }()},
                      {"problem", [] { std::string why; (void)Core::Vkb::XessGlue::Usable(why); return why; }()}, {"runs", XessRuns()},
                      {"faults", c_handover_faults[u32(From::Xess)].load()}, {"fault", Why(handover_fault, From::Xess)}}},
            {"took_over", [] { std::scoped_lock lock{handover_mutex}; return took_over; }()}, // issue 99: the AA of the last hand-over ("" none, "off")
            {"taa", {{"switch", TaaSwitch()}, {"runs", Output::Taa::Runs()}, {"faults", c_handover_faults[u32(From::Taa)].load()},
                     {"fault", Why(handover_fault, From::Taa)},
                     {"camera", false}}}, // no camera for its depth test (the Classic Engine found none in this game either)
            {"size", fmt::format("{}x{}", ctx_w, ctx_h)},
            {"fsr_camera", FsrCameraReport()},
            {"upscale", {{"switch", UpscaleSwitch()}, {"session", Sizes().session}, {"render", fmt::format("{}x{}", Sizes().rw, Sizes().rh)},
                         {"output", fmt::format("{}x{}", Sizes().ow, Sizes().oh)}, {"now", UpscaleNow()}, {"context_output", fmt::format("{}x{}", ctx_ow, ctx_oh)},
                         {"runs", c_up_runs.load()}, {"draws_replaced", c_up_replaced.load()}, {"unusable", c_up_unusable.load()},
                         {"enlarge_without_scene_frame", c_up_no_frame.load()}, {"enlarge_aa_not_upscaling", c_up_not_now.load()},
                         {"inputs_dropped", c_up_dropped.load()}}},
            {"motion_passes", c_motion_passes.load()},
            {"runs", c_runs.load()},
            {"combines_without_inputs", c_no_inputs.load()},
            {"unusable", c_unusable.load()},
            {"failed", c_failed.load()},
            {"history_resets", c_resets.load()},
            {"history_resets_camera_cut", c_cut_resets.load()},
            {"picture_settings", {{"fallback_fsr3", PicturePart('f')}, {"sharpening", PicturePart('s')}, {"upscale_bias", PicturePart('u')}, {"scene_bias", PicturePart('b')}, {"aniso", PicturePart('a')},
                                  {"rcas_passes", Output::Rcas::Passes()}, {"rcas_broken", Output::Rcas::Broken()}, {"sharpness_env_ignored", sharpness_env_noted.load()},
                                  {"scene_bias_draws", c_scene_bias_draws.load()}}},
            {"game_smaa", SmaaReport()},
            {"frame_generation", FgReport()}};
    ReportJitter(report);
    ReportHdr(report, report["upscale"]);
    auto& fg = report["frame_generation"];
    fg["runs_without_sky"] = c_runs_without_sky.load();
    fg["motion_writes"] = c_motion_writes.load();
    fg["learned_images_gone"] = c_learned_gone.load();
    return report;
}

} // namespace Core::Vkb::Aa
