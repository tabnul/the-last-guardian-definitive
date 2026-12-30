// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// The developer keys: what each one does, and hooking them up at the start of the game.

#include "arico/diag/native_dev_keys.h"

extern "C" void tlggpu_overlay_notice(const char* text, float seconds); // app/tlggpu.cpp

#include <ctime>
#include <string>
#include "arico/output/native_capture.h"
#include "arico/diag/native_framewalk.h"
#include "arico/diag/native_marker.h"
#include "arico/diag/native_prof.h"
#include "arico/diag/native_stall.h"
#include "arico/diag/native_timeline.h"
#include "ui/tlg_overlay.h"

namespace Core::DevKeys {

bool Handle(SDL_Keycode key, SDL_Keymod mod) {
    const bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    switch (key) {
    case SDLK_F9:
        // F9: the frame profiler (a 10 s capture into user/log/timeline_f9_<time>.bin/.json) or stops a running one. Shift+F9: the probe profiler
        // (10 s of the named probes; report user/log/prof_<time>.html), or stops it; with the pad recorder on (TLG_PAD_RECORD) Shift+F9 is the recorder's.
        // (owner 2026-12-01) an on-screen notice says it started, stopped and (native_timeline.cpp) was saved
        if (shift || Core::Prof::Recording()) {
            if (!Core::Prof::Stop()) {
                Core::Prof::Start(Core::Prof::DefaultConfig());
                tlggpu_overlay_notice("Probe report: recording 10 s (Shift+F9 stops)", 3.0f);
            } else {
                tlggpu_overlay_notice("Probe report: stopped", 3.0f);
            }
        } else if (!Core::FrameTimeline::StopCapture()) {
            Core::FrameTimeline::StartCapture(10, "f9_" + std::to_string(static_cast<long long>(std::time(nullptr))));
            tlggpu_overlay_notice("Frame report: recording 10 s (F9 stops)", 3.0f);
        } else {
            tlggpu_overlay_notice("Frame report: stopped, saving", 3.0f);
        }
        return true;
    case SDLK_F8:
        // the stall profiler (10 s: what the game's threads wait on, with the guest call site; user/log/stall_<time>.html), or stops a running one
        if (!Core::Stall::Stop()) {
            Core::Stall::Start(10, true);
        }
        return true;
    case SDLK_F5:
        // frame walk: Shift+F5 records every frame event into a ring; F5 freezes at the next frame boundary and writes user/log/framewalk_<time>/, F5 again resumes
        if (shift) {
            Core::FrameWalk::KeyRecord();
        } else {
            Core::FrameWalk::KeyFreeze();
        }
        return true;
    case SDLK_F6:
    case SDLK_F7:
        // glitch marker: F6 full (flight recorder tail, draw table, counters, the presented frame, a note), F7 light; written by a thread of its own
        Core::Marker::Request(key == SDLK_F6 ? 1 : 2);
        return true;
    case SDLK_F12:
        // F12 a screenshot, Shift+F12 5 s of video (user/screenshots)
        if (shift) {
            TlgCapture::RequestVideo(5.0);
        } else {
            TlgCapture::RequestScreenshot();
        }
        return true;
    case SDLK_PRINTSCREEN:
        TlgCapture::RequestScreenshot();
        return true;
    default:
        return false;
    }
}

void InstallHooks() {
    Core::Marker::SetHooks({.screenshot = [](const std::string& path) { TlgCapture::RequestScreenshotTo(path); },
                            .toast = [](int kind) { TlgOverlay::SaveToast(kind); }});
    Core::FrameWalk::SetToastHook([](int kind) { TlgOverlay::SaveToast(kind); });
    Core::FrameWalk::SetThumbHooks({.enable = [](bool on) { TlgCapture::SetThumbs(on); },
                                    .dump = [](const std::string& path) { return TlgCapture::DumpThumbs(path); }});
}

} // namespace Core::DevKeys
