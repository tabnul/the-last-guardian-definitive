// SPDX-License-Identifier: GPL-2.0-or-later
// In-game menu: the Performance, Overlay and Controls tabs (Controls with the sound rows).
#include "tlg_overlay_ui.h"

namespace TlgOverlay::detail {

void PerformanceTab() {
    namespace G = TlgGraphics;
    auto& s = TlgSettings::Get();
    const auto& d = Defaults();
    // tlg: no render-resolution or engine-frame-rate patches here (TLG has its own) and no readback
    // shortcuts: they crash TLG (it needs precise readbacks).
    ImGui::SeparatorText(TR("Live"));
    if (BeginRows("##live")) {
        static const char* const fps_labels[] = {"30", "60", "90", "120", "240", TR("Unlimited")};
        // tlg: the engine ceiling is the launch's frame rate mode (launcher, TLG_FPS): a limit above it
        // has no effect.
        const char* fps_tip = s.applied_engine_fps <= 30
            ? TR("Caps the presented frames. The game runs at 30 FPS (as on PS4); 60 FPS is a launcher option.")
            : s.applied_engine_fps <= 60
            ? TR("Caps the presented frames. 60 FPS mode (launcher): limits above 60 have no effect.")
            : TR("Caps the presented frames. Unlocked mode (launcher): Unlimited follows the display refresh, up to 120.");
        ChoiceRow(TR("Frame rate limit"), s.fps_limit, fps_labels, G::FpsLimits.data(), int(G::FpsLimits.size()),
                  fps_tip, d.fps_limit, 30);
        static const char* const queued_labels[] = {TR("1 (lowest latency)"), "2", TR("Unlimited")};
        ChoiceRow(TR("Frames queued"), s.frames_queued, queued_labels, G::FramesQueued.data(),
                  int(G::FramesQueued.size()), TR("More frames queued: steadier FPS, slower response to input."), d.frames_queued);
        static const char* const batch_labels[] = {TR("Off (recommended)"), "16 MB",
                                                   TR("64 MB (not recommended)")};
        ChoiceRow(TR("GPU readback batch"), s.readback_batch, batch_labels,
                  G::ReadbackBatchMb.data(), int(G::ReadbackBatchMb.size()),
                  TR("When the game reads GPU-written memory, also copy back the other GPU-written data around it. "
                     "Off is fastest (2-5 FPS more in tests); 64 MB is not recommended."),
                  d.readback_batch);
        static const char* const slow_labels[] = {TR("30 FPS during slow motion (advised)"),
                                                  TR("Skip the slow motion")};
        static const int slow_values[] = {0, 1};
        ChoiceRow(TR("Slow-motion freeze fix (60 FPS / unlocked)"),
                  s.slow_motion, slow_labels, slow_values, 2,
                  TR("Fixes a known bug of the game at 60 FPS and unlocked: two slow-motion moments turn choppy and can "
                     "freeze the game. The same bug made the PS4 60 FPS patches freeze here. The moments: the jump to "
                     "Trico's tail (s06_FallingBridge, cutscene fb_110) and the collapsing bridge (s10_Pit). "
                     "Issues #39 and #40. At 30 FPS nothing changes. Applies when the scene starts."),
                  d.slow_motion);
        CheckRow(TR("Texture cleanup after loads"), s.texture_cleanup,
                 TR("After each stage or checkpoint load, frees the textures of earlier stages that the new one does "
                    "not use. Without it they stay in video memory until it runs short. In one test it kept 69 FPS "
                    "where the game had dropped to 57 after 28 loads, but in a longer test the game still got "
                    "slower over many loads (issue #20), so it is off by default for now. Off is the emulator's "
                    "original behaviour."),
                 d.texture_cleanup);
        CheckRow(TR("Keep GPU-only textures"), s.keep_gpu_textures,
                 TR("Keeps a texture the GPU drew into while its only correct copy is on the GPU (a game write right next to it blocks the copy back), until video memory is almost full. Without it, cleanup can throw that picture away and the game gets old data back. From SpartanPort (@maze1377). On by default; turn it off if video memory runs full more often."),
                 d.keep_gpu_textures);
        CheckRow(TR("Build shaders ahead"), s.shader_prebuild,
                 TR("At start, builds the shaders of the shader list that comes with the port in the background, so "
                    "places you see for the first time stutter less. The first start after an update or after "
                    "clearing the shader cache takes longer: loading a stage waits until the build is done. The list "
                    "holds only build recipes, no game code. Applies at the next start. On by default."),
                 d.shader_prebuild);
        // Test switches for the buffer memory return of v0.5.2 (SotC port), issue #38.
        CheckRow(TR("Debug: give back freed buffer memory"), s.arena_release,
                 TR("Since v0.5.2: when the game frees memory, its graphics card copy goes too. Test switch (issue #38): "
                    "turn it off to check whether a problem started with v0.5.2. Off is the behaviour before v0.5.2. "
                    "From the Shadow of the Colossus PC port (@AjncSystem, @Oussama268)."),
                 d.arena_release);
        CheckRow(TR("Debug: texture cleanup follows the driver"), s.gc_live_budget,
                 TR("Since v0.5.2: texture cleanup starts at the video memory the driver offers now, never below the "
                    "start-up limits. Test switch (issue #38): off uses only the start-up limits (the behaviour before "
                    "v0.5.2), so textures are cleaned up sooner."),
                 d.gc_live_budget);
        ImGui::EndTable();
    }
}

void OverlayTab() {
    namespace P = TlgPerfStats;
    auto& s = TlgSettings::Get();
    const auto& d = Defaults();
    if (BeginRows("##overlay_on")) {
        CheckRow(TR("Show overlay (F10)"), s.show_fps, TR("The performance overlay in a corner of the screen."), d.show_fps);
        ImGui::EndTable();
    }
    ImGui::BeginDisabled(!s.show_fps);
    ImGui::SeparatorText(TR("What to show"));
    if (ImGui::BeginTable("##overlay_items", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableNextColumn();
        static const char* const names[] = {"FPS", TR("Frametime"), "Upscaler", TR("GPU (name and use)"), TR("CPU (game)"),
                                            TR("RAM (game / total)"), TR("VRAM (used / available)")};
        for (unsigned item = 0; item < 7; ++item) {
            const unsigned bit = 1u << item;
            bool on = (s.overlay_items & bit) != 0;
            if (ImGui::Checkbox(names[item], &on)) {
                s.overlay_items = on ? (s.overlay_items | bit) : (s.overlay_items & ~bit);
                dirty = true;
            }
        }
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", TR("Preview"));
        ImGui::BeginChild("##preview", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::SetWindowFontScale(s.overlay_scale / 100.0f);
        const std::string text = OverlayText();
        ImGui::TextUnformatted(text.empty() ? TR("(nothing selected)") : text.c_str());
        ImGui::SetWindowFontScale(1.0f);
        ImGui::EndChild();
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Appearance"));
    if (BeginRows("##appearance")) {
        SliderRow(TR("Font size"), s.overlay_scale, 50, 300, "%d%%", TR("Size of the overlay text."), d.overlay_scale);
        static const char* const corners[] = {TR("Top left"), TR("Top right"), TR("Bottom left"), TR("Bottom right")};
        ChoiceRow(TR("Corner"), s.overlay_corner, corners, nullptr, 4, TR("Where the overlay sits."), d.overlay_corner);
        SliderRow(TR("Background opacity"), s.overlay_opacity, 0, 100, "%d%%", TR("0% is no background."), d.overlay_opacity);
        static const char* const layouts[] = {TR("One line"), TR("One item per line")};
        ChoiceRow(TR("Layout"), s.overlay_layout, layouts, nullptr, 2, TR("Items side by side or stacked."), d.overlay_layout);
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    ImGui::SeparatorText(TR("About"));
    if (BeginRows("##about")) {
        const auto& elf = Common::ElfInfo::Instance();
        char text[160];
        std::snprintf(text, sizeof(text), "%.*s v%.*s", int(elf.GameSerial().size()), elf.GameSerial().data(),
                      int(elf.AppVer().size()), elf.AppVer().data());
        InfoRow(TR("Game"), text);
        const u32 total = background_total;
        if (total) {
            std::snprintf(text, sizeof(text), TR("loading %u%%"), u32(u64(background_done) * 100 / total));
        } else {
            std::snprintf(text, sizeof(text), "%s", TR("ready"));
        }
        InfoRow(TR("Shader cache"), text);
        ImGui::EndTable();
    }
}

// Sound output (src/runtime_audio.c, tlg.ini audio_device / audio_surround). The game opens its
// audio at boot, so both apply at the next start. The device list is SDL's (the runtime's own).
void SoundRows() {
    auto& s = TlgSettings::Get();
    ImGui::SeparatorText(TR("Sound"));
    if (!BeginRows("##sound")) {
        return;
    }
    Row(TR("Output device"));
    const std::string device = s.audio_device.Get();
    const std::string current = device.empty() ? std::string(TR("System default")) : device;
    if (ImGui::BeginCombo("##value", current.c_str())) {
        if (ImGui::Selectable(TR("System default"), device.empty()) && !device.empty()) {
            s.audio_device.Set({});
            dirty = true;
        }
        int count = 0;
        SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&count);
        for (int i = 0; ids && i < count; ++i) {
            const char* name = SDL_GetAudioDeviceName(ids[i]);
            if (name && ImGui::Selectable(name, device == name) && device != name) {
                s.audio_device.Set(name);
                dirty = true;
            }
        }
        SDL_free(ids);
        ImGui::EndCombo();
    }
    Help(TR("Where the game's sound goes. Applies at the next start; an unplugged device falls back to the system default."));
    ImGui::PopID();
    CheckRow(TR("Always send 7.1"), s.audio_surround,
             TR("Sends all 8 channels even to a stereo device. Turn on for Windows Sonic or Dolby Atmos for "
                "Headphones (headphone surround). Off: stereo devices get a stereo mix. Applies at the next start."),
             false);
    ImGui::EndTable();
}

// Startup options changed since this launch (applied by "Apply and restart").
// Mouse and keyboard (src/runtime_pad.c): the mouse settings apply at once; the layout is the
// default one unless the launcher's Controls (tlg.ini key_map) or TLG_KEY_MAP changed it.
void ControlsTab() {
    auto& s = TlgSettings::Get();
    const auto& d = Defaults();
    ImGui::SeparatorText(TR("Mouse"));
    if (BeginRows("##mouse")) {
        CheckRow(TR("Mouse turns the camera"), s.mouse_enabled,
                 TR("The game window takes the mouse while it has focus. Esc releases it; a click in the window takes it back."), d.mouse_enabled);
        ImGui::BeginDisabled(!s.mouse_enabled);
        FloatRow(TR("Sensitivity"), s.mouse_sensitivity, 0.1f, 5.0f, "%.2f",
                 TR("How far the camera turns for the same mouse movement."), d.mouse_sensitivity);
        CheckRow(TR("Invert Y axis"), s.mouse_invert_y,
                 TR("Moving the mouse forward looks down."), d.mouse_invert_y);
        FloatRow(TR("Smoothing"), s.mouse_smoothing, 0.0f, 0.9f, "%.2f",
                 TR("Evens out the camera motion; higher values feel softer and a little slower."), d.mouse_smoothing);
        FloatRow(TR("Acceleration"), s.mouse_accel, 0.0f, 2.0f, "%.2f",
                 TR("Fast movements turn more than slow ones. 0 is linear."), d.mouse_accel);
        FloatRow(TR("Anti-dead zone"), s.mouse_deadzone, 0.0f, 0.5f, "%.2f",
                 TR("Small mouse movements skip the game's stick dead zone. Raise it if slow movements do nothing."), d.mouse_deadzone);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Controller"));
    if (BeginRows("##padicons")) {
        static const char* const icon_labels[] = {TR("Automatic"), "PlayStation", "Xbox"};
        static const int icon_values[] = {0, 1, 2};
        ChoiceRow(TR("Button icons"), s.button_icons, icon_labels, icon_values, 3,
                  TR("The controller drawn in the game's button hints. Automatic follows the controller used last."),
                  0);
        CheckRow(TR("Hide button hints"), s.hide_hints,
                 TR("The game's button hint boxes are never shown. The tutorial still runs in the background, so nothing is skipped."),
                 false);
        ImGui::EndTable();
    }
    if (BeginRows("##combos")) {
        const char* labels[4] = {TR("Quit game (hold 2 seconds)"), TR("In-game menu"), TR("QA menu"),
                                 TR("Photo mode on / off")};
        const u32 defaults[4] = {TlgSettings::PadComboQuit, TlgSettings::PadComboMenu, TlgSettings::PadComboQa,
                                 TlgSettings::PadComboPhoto};
        for (int slot = 0; slot < 4; ++slot) {
            Row(labels[slot]);
            if (capture_slot == slot) {
                ImGui::TextUnformatted(TR("Hold the buttons, then release..."));
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("Cancel"))) {
                    capture_slot = -1;
                }
            } else {
                const u32 combo = ComboSlot(slot)->load();
                ImGui::TextUnformatted(TlgSettings::ComboLabel(combo).c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("Set"))) {
                    capture_slot = slot;
                    capture_mask = 0;
                    capture_ignore = pad_mask;
                }
                if (combo != defaults[slot]) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton(TR("Default"))) {
                        ComboSlot(slot)->store(defaults[slot]);
                        dirty = true;
                    }
                }
            }
            ImGui::PopID();
        }
        Row(TR("Quit game (keyboard)"));
        if (quit_key_capture) {
            ImGui::TextUnformatted(TR("Press the key, for example Ctrl+X..."));
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("Cancel"))) {
                quit_key_capture = false;
            }
        } else {
            const std::string label = TlgSettings::QuitKeyLabel(s.quit_key_mods, s.quit_key);
            ImGui::TextUnformatted(label.empty() ? TR("off") : label.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("Set"))) {
                quit_key_capture = true;
            }
            if (s.quit_key) {
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("Off"))) {
                    s.quit_key = 0;
                    s.quit_key_mods = 0;
                    dirty = true;
                }
            }
            if (s.quit_key != TlgSettings::QuitKeyDefaultKey || s.quit_key_mods != TlgSettings::QuitKeyDefaultMods) {
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("Default"))) {
                    s.quit_key = TlgSettings::QuitKeyDefaultKey;
                    s.quit_key_mods = TlgSettings::QuitKeyDefaultMods;
                    dirty = true;
                }
            }
        }
        ImGui::PopID();
        ImGui::EndTable();
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", TR("Set: press and hold two or more buttons together, then let go. The keyboard quit key needs Ctrl or Alt with a letter or number, or an F key. Insert opens this menu."));
    ImGui::PopTextWrapPos();
    ImGui::SeparatorText(TR("Photo mode"));
    if (BeginRows("##photobuttons")) {
        CheckRow(TR("Invert look up / down"), s.photo_invert_y,
                 TR("Pushing the right stick forward looks down, as in a plane."), d.photo_invert_y);
        for (int i = 0; i < PhotoSlotCount; ++i) {
            const int slot = PhotoSlotFirst + i;
            Row(TR(TlgFun::PhotoButtonNames[i]));
            if (capture_slot == slot) {
                ImGui::TextUnformatted(TR("Press a button..."));
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("Cancel"))) {
                    capture_slot = -1;
                }
            } else {
                const u32 button = ComboSlot(slot)->load();
                ImGui::TextUnformatted(TlgSettings::ComboLabel(button).c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("Set"))) {
                    capture_slot = slot;
                    capture_mask = 0;
                    capture_ignore = pad_mask;
                }
                if (button != PhotoSlots[i].fallback) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton(TR("Default"))) {
                        ComboSlot(slot)->store(PhotoSlots[i].fallback);
                        dirty = true;
                    }
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", TR("One button each. Left stick flies, right stick looks around. The buttons only count while photo mode is on."));
    ImGui::PopTextWrapPos();
    ImGui::SeparatorText(TR("Keyboard and mouse layout"));
    if (BeginRows("##layout")) {
        InfoRow(TR("Move / camera"), TR("WASD / mouse or arrow keys"));
        InfoRow(TR("Jump (Cross)"), TR("Space"));
        InfoRow(TR("Grab, hold on (Triangle)"), TR("Left click or Q"));
        InfoRow(TR("Call Trico (R1)"), TR("Right click or 3"));
        InfoRow(TR("Square / Circle"), TR("E or middle click / Left Shift"));
        InfoRow("L1 / L2 / R2", "1 / R / F");
        InfoRow("L3 / R3", "Z / C");
        InfoRow(TR("D-pad"), "I J K L");
        InfoRow("Options", "Enter");
        InfoRow(TR("Touchpad (photo / pause)"), "Tab / Backspace");
        InfoRow(TR("Release the mouse"), "Esc");
        const char* env = std::getenv("TLG_KEY_MAP");
        const std::string remap = env && env[0] ? std::string(env) : s.key_map.Get();
        if (!remap.empty()) {
            InfoRow(TR("Remapped (launcher)"), remap.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", TR("Remap keys and mouse buttons in the launcher (Controls); it applies at the next start."));
    ImGui::PopTextWrapPos();
    SoundRows();
}

} // namespace TlgOverlay::detail
