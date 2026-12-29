// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FSR 3.1 and FSR 4 in our antialiasing: made, run for one frame, freed. The work itself is in vkb_fsr3.h and native_vkb_fsr4.h.

#include <atomic>
#include <string>

#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/output/native_vkb_aa_session.h"
#include "arico/output/native_vkb_fsr4.h"
#include "arico/output/output_barrier.h"
#include "arico/output/vkb_fsr3.h"
#include "arico/vk/vk_context.h"

namespace Core::Vkb::Aa {
namespace {
bool fsr4_made = false; ///< the FSR 4 provider exists (Fsr4::Create returned Ok)
std::atomic<u64> c_fsr4_runs{0};
std::atomic<u64> c_fsr_camera_real{0};    ///< FSR 3.1 / FSR 4 frames given the game's camera
std::atomic<u64> c_fsr_camera_standin{0}; ///< FSR 3.1 / FSR 4 frames given the stand-in camera (none read)

/// A chosen FSR 4 that cannot run: a fault, said in the log and on screen (owner, pull request 51: no quiet switch); FSR 3.1 native AA takes over
/// (HandOver) so the game keeps its anti-aliasing
void Fsr4Fault(const std::string& why) {
    HandOver(From::Fsr4, *instance, why, true);
}
} // namespace

bool Fsr4Switch() {
    static const bool on = Core::Diag::On("TLG_VKB_FSR4", true);
    return on;
}

void CreateFsr4(u32 ow, u32 oh) {
    // as the Classic Engine's Fsr4Upscaler::CreateBackend for the engine upscale: the model of the applied preset (native under the resolution patch, its RenderPreset) for
    // the output size, render and upscale sizes up to the output size
    const auto start = Fsr4::Create(*instance, ow, oh);
    if (start == Fsr4::Start::Ok) {
        fsr4_made = true;
    } else if (start == Fsr4::Start::NoModel) {
        // the owner's one exception: the FSR 4 files are not installed, FSR 3.1 instead with an info line, nothing on screen
        HandOver(From::Fsr4, *instance, "its model files are not installed: " + Fsr4::Problem(), false);
    } else {
        Fsr4Fault(Fsr4::Problem());
    }
}

bool Fsr4Made() {
    return fsr4_made;
}

void DestroyFsr() {
    Output::Fsr3::Destroy();
    if (fsr4_made) {
        Fsr4::Destroy();
        fsr4_made = false;
    }
}

RunResult RunFsr3(vk::CommandBuffer cmd, const Output::Frame& out) {
    return Output::Fsr3::Record(cmd, out) ? RunResult::Ran : RunResult::Failed;
}

RunResult RunFsr4(vk::CommandBuffer cmd, const Output::Frame& out) {
    if (!Fsr4::Record(cmd, out)) {
        Fsr4Fault(Fsr4::Problem()); // this frame keeps the scene colour as drawn; FSR 3.1 from the next one
        Output::Barrier(cmd);
        return RunResult::HandedOver;
    }
    c_fsr4_runs.fetch_add(1, std::memory_order_relaxed);
    return RunResult::Ran;
}

void CountFsrCamera(bool real) {
    (real ? c_fsr_camera_real : c_fsr_camera_standin).fetch_add(1, std::memory_order_relaxed);
}

u64 Fsr4Runs() {
    return c_fsr4_runs.load();
}

nlohmann::json FsrCameraReport() {
    return {{"real", c_fsr_camera_real.load()}, {"standin", c_fsr_camera_standin.load()}};
}

} // namespace Core::Vkb::Aa
