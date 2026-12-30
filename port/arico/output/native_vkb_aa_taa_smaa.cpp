// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// TAA in our antialiasing (the work itself is in vkb_taa.h), and the rule that leaves out the game's own SMAA.

#include <atomic>
#include <string>

#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/output/native_vkb_aa_session.h"
#include "arico/output/vkb_taa.h"
#include "arico/vk/vk_context.h"
#include "platform/settings/tlg_settings.h"

namespace Core::Vkb::Aa {
namespace {
std::atomic<u64> c_smaa_drawn{0}, c_smaa_cleared_aa{0}, c_smaa_cleared_row_off{0}; ///< ClearGameSmaa's decisions
} // namespace

bool TaaSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_TAA", true);
    return on;
}

void CreateTaa(u32 w, u32 h) {
    std::string why;
    if (!Output::Taa::Create(*instance, w, h, why)) {
        DestroyContext(); // a history made before the failure
        HandOver(From::Taa, *instance, why, true); // a fault, said in the log and on screen, as for FSR 4
    }
}

RunResult RunTaa(vk::CommandBuffer cmd, const Output::Frame& out) {
    Output::Taa::Record(cmd, out);
    return RunResult::Ran;
}

bool SmaaRowOffSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_SMAA_ROW_OFF", true);
    return on;
}

/// The anti-aliasing row says Off (tlg_overlay.cpp: told apart from "Game's own (SMAA)" by game_smaa)
static bool SmaaRowOff() {
    const auto& settings = TlgSettings::Get();
    return settings.upscaler == TlgSettings::UpscalerOff && !settings.game_smaa && TlgSettings::RenderPreset() == TlgSettings::NativeAA && !TlgSettings::AaOn() &&
           SmaaRowOffSwitch();
}

bool GameSmaaLeftOut() {
    return Running() || SmaaRowOff();
}

bool ClearGameSmaa() {
    if (Running()) {
        c_smaa_cleared_aa.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (SmaaRowOff()) {
        c_smaa_cleared_row_off.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    c_smaa_drawn.fetch_add(1, std::memory_order_relaxed);
    return false;
}

nlohmann::json SmaaReport() {
    return {{"row_off_switch", SmaaRowOffSwitch()}, {"drawn", c_smaa_drawn.load()}, {"cleared_for_our_aa", c_smaa_cleared_aa.load()},
            {"cleared_row_off", c_smaa_cleared_row_off.load()}};
}

} // namespace Core::Vkb::Aa
