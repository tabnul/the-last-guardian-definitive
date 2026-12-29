// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// DLAA and the DLSS upscale in our antialiasing: when it can run, one frame, and what happens when a frame fails. The work itself is in native_vkb_dlss_glue.h.

#include <string>

#include "arico/diag/switch_reader.h"
#include "arico/output/native_vkb_aa_session.h"
#include "arico/output/native_vkb_dlss_glue.h"
#include "arico/output/output_barrier.h"
#include "arico/vk/vk_context.h"
#include "base/log.h"

namespace Core::Vkb::Aa {

/// TLG_VKB_DLAA_FALLBACK=0: the old way for DLAA (issue 99): DLAA without DLSS is FSR 3.1, an installed DLSS that cannot start or fails is AA off for the session
bool DlaaFallbackSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_DLAA_FALLBACK", true);
    return on;
}

/// DLAA as chosen, or (DLSS installed but its bridge or NGX did not come up with our device) the fallback at the start
Kind DlaaOrFallback(const Core::Vk::Context& inst) {
    std::string why;
    if (!DlaaFallbackSwitch() || DlssGlue::Usable(why)) {
        return Kind::Dlaa;
    }
    return HandOver(From::Dlaa, inst, "DLSS is installed but cannot start: " + why, true);
}

RunResult RunDlaa(vk::CommandBuffer cmd, const Output::Frame& out) {
    if (DlssGlue::Run(instance->GetDevice(), cmd, out)) {
        return RunResult::Ran;
    }
    if (!DlaaFallbackSwitch()) {
        LOG_ERROR(Render_Vulkan, "vkb aa: DLAA failed; AA off"); // TLG_VKB_DLAA_FALLBACK=0: the old way
        Output::Barrier(cmd);
        return RunResult::Failed;
    }
    // issue 99: this frame keeps the scene colour as drawn; the AA that takes over runs from the next one (EnsureContext makes it)
    std::string why;
    if (DlssGlue::Usable(why)) {
        why = "DLSS did not run on a frame";
    }
    HandOver(From::Dlaa, *instance, why, true);
    DlssGlue::Release(instance->GetDevice()); // DLAA is not used again this session
    Output::Barrier(cmd);
    return RunResult::HandedOver;
}

} // namespace Core::Vkb::Aa
