// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// XeSS in our antialiasing: when it can run, one frame, and what happens when a frame fails. The work itself is in native_vkb_xess_glue.h.

#include <atomic>
#include <string>

#include "arico/output/native_vkb_aa_session.h"
#include "arico/output/native_vkb_xess_glue.h"
#include "arico/output/output_barrier.h"
#include "arico/vk/vk_context.h"

namespace Core::Vkb::Aa {
namespace {
std::atomic<u64> c_xess_runs{0};
} // namespace

/// XeSS as chosen (XessGlue: the XeSS wrapper, libxess.dll on Windows), or, where it cannot run (Linux; no library; a card or driver XeSS refuses;
/// TLG_VKB_XESS=0), the hand-over to FSR 3.1 that pull request 187 gave every choice the engine has no AA for: a fault, an error line and a notice
Kind XessOrHandOver(const Core::Vk::Context& inst) {
    std::string why;
    if (XessGlue::Usable(why)) {
        return Kind::Xess;
    }
    return HandOver(From::Choice, inst, "XeSS was chosen, but " + why, true);
}

/// It gets the inputs DLAA gets (the Classic Engine's RecordXess gave XeSS what it gave DLSS): the scene colour and depth, the motion in render pixels, the
/// jitter this frame's geometry had. XeSS has no sharpening of its own (the RCAS passes come after it, as for DLAA).
/// Issue 188: at the game's enlarge pass the game's 8-bit frame read as sRGB goes in, the output has the output size (as its RunGameUpscale)
RunResult RunXess(vk::CommandBuffer cmd, const Output::Frame& out) {
    std::string why;
    if (XessGlue::Run(instance->GetDevice(), cmd, out, why)) {
        c_xess_runs.fetch_add(1, std::memory_order_relaxed);
        return RunResult::Ran;
    }
    // as DLAA (issue 99) and the Classic Engine's XeSS ("XeSS failed; falling back to FSR 3.1"): this frame keeps the scene colour as drawn,
    // FSR 3.1 runs from the next one (the hand-over line says which step failed)
    HandOver(From::Xess, *instance, why, true);
    XessGlue::Release();
    Output::Barrier(cmd);
    return RunResult::HandedOver;
}

u64 XessRuns() {
    return c_xess_runs.load();
}

} // namespace Core::Vkb::Aa
