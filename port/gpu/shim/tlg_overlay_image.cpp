// SPDX-License-Identifier: GPL-2.0-or-later
// In-game menu: the Image tab (graphics presets and every look setting).
#include "tlg_overlay_ui.h"

namespace TlgOverlay::detail {

// tlg: graphics presets (TlgSettings::GraphicsPresetNames): every look setting at once, the
// texture pack included. Changing a setting by hand shows "Custom".
const char* PresetLabel(int index, const std::string& name) {
    return index == 0 ? TR("Stock (as shipped)")
           : index == 1 ? TR("Recommended (default)")
           : index == 2 ? TR("Low-end PC")
                        : name.c_str();
}

void PresetRows() {
    const std::vector<std::string> names = TlgSettings::GraphicsPresetNames();
    const int current = TlgSettings::MatchingGraphicsPreset();
    Row(TR("Graphics preset"));
    if (ImGui::BeginCombo("##value", current < 0 ? TR("Custom") : PresetLabel(current, names[current]))) {
        for (int i = 0; i < int(names.size()); ++i) {
            if (ImGui::Selectable(PresetLabel(i, names[i]), i == current)) {
                TlgSettings::ApplyGraphicsPreset(i);
                dirty = true;
            }
        }
        ImGui::EndCombo();
    }
    Help(TR("Switches all settings on this tab and the texture pack at once, live. Stock is the game as shipped; Recommended is the default; Low-end PC is Stock with shadows at 50% distance and Lite shadows, for older or weaker PCs. Your own presets are files in the presets folder, also listed in the launcher."));
    ImGui::PopID();
    static char name[48] = "";
    Row(TR("Save as preset"));
    const ImGuiStyle& style = ImGui::GetStyle();
    const char* save = TR("Save");
    const char* remove = TR("Delete");
    const bool own = current >= TlgSettings::BuiltInPresets;
    float buttons = ImGui::CalcTextSize(save).x + style.FramePadding.x * 2 + style.ItemSpacing.x;
    if (own) buttons += ImGui::CalcTextSize(remove).x + style.FramePadding.x * 2 + style.ItemSpacing.x;
    ImGui::SetNextItemWidth(-buttons);
    ImGui::InputTextWithHint("##name", TR("name"), name, sizeof(name));
    Help(TR("Saves the current settings under this name (an existing preset with the name is replaced)."));
    ImGui::SameLine();
    ImGui::BeginDisabled(name[0] == '\0');
    if (ImGui::Button(save) && TlgSettings::SaveGraphicsPreset(name) >= 0) {
        name[0] = '\0';
    }
    ImGui::EndDisabled();
    if (own) {
        ImGui::SameLine();
        if (ImGui::Button(remove)) {
            TlgSettings::DeleteGraphicsPreset(current);
        }
        Help(TR("Deletes the selected preset file. The settings stay as they are."));
    }
    ImGui::PopID();
}

void ImageTab() {
    namespace G = TlgGraphics;
    auto& s = TlgSettings::Get();
    const auto& d = Defaults();
    ImGui::SeparatorText(TR("Preset"));
    if (BeginRows("##preset")) {
        PresetRows();
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Display"));
    if (BeginRows("##display")) {
        static const char* const modes[] = {TR("Windowed"), TR("Borderless window"), TR("Fullscreen")};
        ChoiceRow(TR("Display mode"), s.display_mode, G::DisplayModeCount == 3 ? modes : G::DisplayModeNames.data(),
                  nullptr, G::DisplayModeCount, TR("Windowed, borderless window or exclusive fullscreen."), d.display_mode);
        CheckRow("VSync", s.vsync, TR("Waits for the monitor: no tearing, a little more input delay."), d.vsync);
        CheckRow("HDR", s.hdr,
                 TR("The game's own HDR10 output, used when HDR is on in Windows display settings. Applies after a restart."), d.hdr);
        static const char* const fg_labels[] = {TR("Off"), "DLSS", "FSR 3.1"};
        static const int fg_values[] = {0, 1, 2};
        // tlg: greyed out and shown as Off while the game runs at 30 FPS (launch mode or Frame
        // rate limit): the game treats it as off then (TlgSettings::EffectiveFrameGeneration) and
        // the stored choice comes back with a higher rate. DLSS alone is greyed on a card without
        // DLSS frame generation.
        {
            const bool blocked = TlgSettings::FrameGenerationBlocked();
            const bool dlss_fg = s.dlss_fg_supported != 0;
            const int stored = s.frame_generation;
            const int shown = blocked || (stored == 1 && !dlss_fg) ? 0 : stored;
            static std::string fg_help;
            fg_help = TR("Shows one made-up image between two game frames: smoother motion, a little more input delay. DLSS needs NVIDIA RTX 40 or newer; FSR is not tied to one brand.");
            fg_help += ' ';
            fg_help += blocked ? TR("Off now: the game runs at 30 FPS (frame rate mode or Frame rate limit), too low for frame generation. Your choice comes back at a higher frame rate.")
                               : TR("With VSync on, the screen's refresh rate must be at least twice the game's frame rate.");
            Row(TR("Frame generation"));
            ImGui::BeginDisabled(blocked);
            if (ImGui::BeginCombo("##value", fg_labels[shown])) {
                for (int i = 0; i < 3; ++i) {
                    ImGui::BeginDisabled(i == 1 && !dlss_fg);
                    if (ImGui::Selectable(fg_labels[i], i == shown) && i != shown) {
                        Store(s.frame_generation, fg_values[i], true);
                    }
                    ImGui::EndDisabled();
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            Help(fg_help.c_str(), {ChoiceLabel(fg_labels, fg_values, 3, d.frame_generation), ""});
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    const int iw = s.image_width, ih = s.image_height, ww = s.window_width, wh = s.window_height;
    // tlg: only spatial filters on the final image. The temporal upscalers (FSR 3/4, DLSS) work on
    // the scene color (vk_temporal_upscaler), so they are not offered here.
    ImGui::SeparatorText(TR("Sharpening"));
    if (BeginRows("##scaling")) {
        // tlg: one Sharpening setting (2026-11-07): with DLSS / FSR / TAA it is their own RCAS in
        // the AA step (scene only, the UI stays crisp), with Built-in AMD CAS on the final picture.
        const bool aa_sharpens = TlgSettings::AaSharpenedRecently();
        CheckRow(TR("Sharpening"), s.sharpen,
                 aa_sharpens ? TR("Sharpens the image. Now done by the anti-aliasing step itself (its RCAS), on the scene only.")
                             : TR("Sharpens the image. With Built-in it is AMD CAS on the final picture; with DLSS, FSR or TAA their own sharpening."),
                 d.sharpen, false);
        ImGui::BeginDisabled(!s.sharpen);
        {
            Row(TR("Sharpening strength"));
            const Marks marks{Format("%.0f%%", d.sharpness * 100.0f), ""};
            ImGui::SetNextItemWidth(-ResetWidth(false));
            float pct = s.sharpness * 100.0f;
            if (ImGui::SliderFloat("##value", &pct, 0.0f, 400.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
                Store(s.sharpness, std::clamp(std::round(pct) / 100.0f, 0.0f, 4.0f), true);
            }
            Help(aa_sharpens ? TR("How strong the sharpening is. Up to 100%: the upscaler's own sharpening; every 100% above adds one more sharpening pass.")
                             : TR("How strong the sharpening is. CAS stops at 100%."), marks);
            ResetButtons(s.sharpness, d.sharpness.load(), std::optional<float>(), marks);
            ImGui::PopID();
        }
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Upscaling and anti-aliasing"));
    if (BeginRows("##antialiasing")) {
        namespace S = TlgSettings;
        // tlg: three rows (user, 2026-11-10, laid out as Ratchet & Clank: Rift Apart). Upscale
        // method: Off or an upscaler (Built-in, DLSS, FSR 3.1, FSR 4); supersampling removed
        // (user 2026-11-10). Upscale quality: the render size (the launcher patches it in at
        // start, so it needs a restart). Anti-aliasing: free to choose only with method Off; an
        // upscaler is its own anti-aliasing, the row then shows Off, greyed out. Stored as before:
        // preset (0 off, 1-4 upscaling) and upscaler (the upscaler, or the anti-aliasing at
        // method Off). DLSS needs tlg_dlss.dll and an NVIDIA RTX card, FSR 4 a
        // card with its shader features; both grey out when the card lacks them.
        // TAA (test 2026-11-07): our own light temporal AA, native size only.
        // XeSS (issue #62): Intel's libxess.dll, any card with its shader features; Windows only.
        enum Method { MethodOff, MethodBuiltIn, MethodDlss, MethodFsr3, MethodFsr4, MethodXess, MethodCount };
        static const char* const method_labels[MethodCount] = {TR("Off"), TR("Built-in (game)"), "DLSS (NVIDIA)",
                                                               "FSR 3.1", "FSR 4", "XeSS (Intel)"};
        static const int method_upscalers[MethodCount] = {-1, S::UpscalerOff, S::UpscalerDlss, S::UpscalerFsr3,
                                                          S::UpscalerFsr4, S::UpscalerXess};
        const int upscaler = S::SelectedUpscaler() == S::UpscalerFsr411 ? int(S::UpscalerFsr4) : S::SelectedUpscaler();
        const int preset = std::clamp(s.preset.load(), 0, int(S::UltraPerformance));
        int method = MethodOff;
        if (preset == S::NativeAA || upscaler == S::UpscalerTaa) {
            method = MethodOff;  // TAA always runs at native size (RenderPreset)
        } else {
            for (int i = MethodBuiltIn; i < MethodCount; ++i) {
                if (method_upscalers[i] == upscaler) method = i;
            }
        }
        Row(TR("Upscale method"));
        if (ImGui::BeginCombo("##value", method_labels[method])) {
            for (int i = 0; i < MethodCount; ++i) {
                const bool supported = (i != MethodDlss || s.dlss_supported) && (i != MethodFsr4 || s.fsr4_supported) &&
                                       (i != MethodXess || s.xess_supported);
                ImGui::BeginDisabled(!supported);
                if (ImGui::Selectable(method_labels[i], i == method) && i != method) {
                    if (i == MethodOff) {
                        s.preset = S::NativeAA;
                    } else {
                        if (method == MethodOff) s.preset = S::Quality;
                        S::SetUpscaler(method_upscalers[i]);
                    }
                    dirty = true;
                }
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
        Help(!s.dlss_supported && s.dlss_problem.load()
                 ? s.dlss_problem.load()
                 : TR("How the image gets its size. Off: drawn at the screen's size. Built-in, DLSS, FSR 3.1, FSR 4 and XeSS: drawn smaller and enlarged, for more speed; DLSS needs an NVIDIA RTX card, FSR 4 any recent card (not only AMD; sharper and steadier than FSR 3.1), XeSS any recent card on Windows (best on Intel Arc), FSR 3.1 runs on any card, Built-in is the game's own upscale pass. An upscaler also smooths the edges itself. F8 switches between Built-in and your choice in game."),
             {method_labels[MethodOff], ""});
        ImGui::PopID();
        static const char* const quality_labels[S::UltraPerformance + 1] = {
            TR("Off"), TR("Quality"), TR("Balanced"),
            TR("Performance"), TR("Ultra Performance")};
        const auto preset_name = [](int p) {
            return std::string(quality_labels[std::clamp(p, 0, int(S::UltraPerformance))]);
        };
        int ow = 0, oh = 0, rw = 0, rh = 0;
        S::OutputSize(ow, oh);
        S::PresetRenderSize(s.preset, ow, oh, rw, rh);
        static std::string quality_help;
        quality_help = preset_name(s.preset) + ": ";
        if (s.preset == S::NativeAA) {
            quality_help += Format(TR("renders at the output size, %dx"), ow) + Format("%d.", oh);
        } else {
            quality_help += Format(TR("renders at %dx"), rw) + Format("%d, ", rh) +
                            Format(TR("upscaled to %dx"), ow) + Format("%d.", oh);
        }
        if (s.preset != s.startup_preset) {
            int aw = 0, ah = 0;
            S::PresetRenderSize(s.startup_preset, ow, oh, aw, ah);
            quality_help += Format(TR(" Until the restart the game keeps rendering at %dx"), aw) +
                            Format("%d (", ah) + preset_name(s.startup_preset) + ").";
        }
        quality_help += TR(" Output / 1.5 (Quality), 1.7 (Balanced), 2 (Performance) or 3 (Ultra Performance) per side; the upscaler fills in the rest. Set at start, so changing it needs Apply and restart.");
        Row(TR("Upscale quality (requires restart)"));
        ImGui::BeginDisabled(method == MethodOff);
        if (ImGui::BeginCombo("##value", method == MethodOff ? "" : quality_labels[preset])) {
            for (int i = S::Quality; i <= S::UltraPerformance; ++i) {
                if (ImGui::Selectable(quality_labels[i], i == preset) && i != preset) {
                    s.preset = i;
                    dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        Help(quality_help.c_str());
        ImGui::PopID();
        // Off: no anti-aliasing at all (the game's SMAA cleared too, user 2026-11-22); Game's own:
        // the game's SMAA only. Both are upscaler Off, told apart by game_smaa.
        static const char* const aa_labels[] = {TR("Off"), TR("Game's own (SMAA)"), "DLAA (NVIDIA)", "FSR 3.1",
                                                "FSR 4", "TAA", "XeSS Native AA"};
        static const int aa_values[] = {S::UpscalerOff, S::UpscalerOff, S::UpscalerDlss, S::UpscalerFsr3,
                                        S::UpscalerFsr4, S::UpscalerTaa, S::UpscalerXess};
        constexpr int aa_count = int(std::size(aa_values));
        constexpr int aa_game = 1;
        // An upscaler as the method: the row shows Off, greyed out (user, 2026-11-10).
        const bool aa_free = method == MethodOff;
        int aa_index = 0;
        for (int i = aa_game + 1; i < aa_count && aa_free; ++i) {
            if (aa_values[i] == upscaler) aa_index = i;
        }
        if (aa_free && upscaler == S::UpscalerOff && s.game_smaa) aa_index = aa_game;
        Row(TR("Anti-aliasing"));
        ImGui::BeginDisabled(method != MethodOff);
        if (ImGui::BeginCombo("##value", aa_labels[aa_index])) {
            for (int i = 0; i < aa_count; ++i) {
                const bool supported = (aa_values[i] != S::UpscalerDlss || s.dlss_supported) &&
                                       (aa_values[i] != S::UpscalerFsr4 || s.fsr4_supported) &&
                                       (aa_values[i] != S::UpscalerXess || s.xess_supported);
                ImGui::BeginDisabled(!supported);
                if (ImGui::Selectable(aa_labels[i], i == aa_index) && i != aa_index) {
                    S::SetUpscaler(aa_values[i]);
                    if (i == 0) s.game_smaa = false;
                    dirty = true;
                }
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        Help(TR("Smooths jagged edges. Yours to choose with Upscale method Off; an upscaler does its own. DLAA (NVIDIA RTX cards) and FSR 4 (any recent card) are the sharpest, XeSS Native AA (any recent card, Windows only) is close, FSR 3.1 runs on any card, TAA is lighter and softer. Game's own keeps only the game's SMAA, Off smooths nothing."),
             {s.dlss_supported ? "DLAA (NVIDIA)" : aa_labels[s.fsr4_supported ? 4 : 3], ""});
        ImGui::PopID();
        CheckRow("SMAA 1x", s.smaa,
                 TR("Smooths jagged edges (feathers, grass, railings) on the final image. The game draws its HUD and subtitles into the same image, so text edges are smoothed too. About 0.2 to 0.4 ms per frame at 1080p (RTX 2060)."), d.smaa, false);
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Enhancements"));
    if (BeginRows("##enhancements")) {
        static const char* const shadow_labels[] = {TR("Game (2048)"), "4096", "8192"};
        static const int shadow_values[] = {1, 2, 4};
        ChoiceRow(TR("Shadow resolution"), s.shadow_scale, shadow_labels, shadow_values, 3,
                  TR("Draws the shadow maps at 2x or 4x the game's 2048x2048 (default: Game). The main gain is much less shimmer of tree and leaf shadows, with any anti-aliasing. 8192 costs about 8 FPS and up to about 2 GB of video memory (4096 about a quarter of that). With 8 GB of video memory or less keep Game: running out causes stutter and crashes."), d.shadow_scale, 1);
        SliderRow(TR("Field of view"), s.fov, 50, 110, "%d°",
                  TR("Camera field of view. Default 70° is as shipped; higher shows more around the boy. Applies while the game runs (not in the paused menu)."), d.fov, 70);
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Game effects (100% = as shipped)"));
    if (BeginRows("##effects")) {
        SliderRow(TR("Ambient occlusion"), s.ssao, 0, 400, "%d%%",
                  TR("Strength of the contact shadows in corners and under grass. 0% turns the pass off (saves a little GPU time). Above 150% the half-resolution AO shows blocky halos."), d.ssao, 100);
        SliderRow(TR("Bloom"), s.bloom, 0, 400, "%d%%",
                  TR("Glow around bright light. 0% turns the pass off."), d.bloom, 100);
        SliderRow(TR("Screen-space reflections"), s.ssr, 0, 400, "%d%%",
                  TR("Reflections and light glare on water and wet stone. 0% turns the pass off."), d.ssr, 100);
        SliderRow(TR("Motion blur"), s.motion_blur, 0, 400, "%d%%",
                  TR("Camera motion blur. 0% turns the pass off."), d.motion_blur, 100);
        SliderRow(TR("Vignette"), s.vignette, 0, 100, "%d%%",
                  TR("Darkened screen corners. The game ships with this off: 0% is as shipped and recommended."), d.vignette, 0);
        SliderRow(TR("Game sharpening"), s.game_sharpen, 0, 100, "%d%%",
                  TR("The game's own sharpening filter. On by default: 100% is the original and the maximum (recommended)."), d.game_sharpen, 100);
        SliderRow(TR("Fog distance"), s.fog_distance, 25, 400, "%d%%",
                  TR("Where the fog starts and reaches full strength. Default 100% is as shipped; lower brings the fog closer."), d.fog_distance, 100);
        SliderRow(TR("Shadow distance"), s.shadow_distance, 10, 100, "%d%%",
                  TR("How far away objects still get sharp shadows. Default 100% is as shipped. 50% gives a few to 10% more FPS on older CPUs and the Steam Deck; far shadows get softer, near ones stay the same."), d.shadow_distance, 100);
        static const char* const lite_labels[] = {TR("Off (default)"), TR("On (lighter)")};
        static const int lite_values[] = {0, 1};
        ChoiceRow(TR("Lite shadows"), s.shadow_lite, lite_labels, lite_values, 2,
                  TR("Leaves out the closest of the game's four shadow layers, as the game itself does in some areas. A few % more FPS on older CPUs and the Steam Deck; shadows close to the camera get a little softer. Off is as shipped."), d.shadow_lite, 0);
        SliderRow(TR("Haze color fringe"), s.haze_fringe, 0, 100, "%d%%",
                  TR("The game's chromatic aberration on the light haze: yellow and blue edges around objects against fog, strongest toward the screen edges. Sharp anti-aliasing (DLAA, DLSS) makes it stand out more. Default 0% gives clean edges; 100% is as shipped."), d.haze_fringe, 100);
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Wind and foliage"));
    if (BeginRows("##wind")) {
        static const char* const grass_labels[] = {TR("Every 4th frame (game)"),
                                                   TR("Every frame (default)")};
        static const int grass_values[] = {0, 1};
        ChoiceRow(TR("Grass animation"), s.grass_smooth, grass_labels, grass_values, 2,
                  TR("The game moves most grass only every 4th frame, which looks choppy at high frame rates. Every frame (default) moves it smoothly."), d.grass_smooth, 0);
        SliderRow(TR("Boy wind (hair + clothing)"), s.boy_wind, 0, 200, "%d%%",
                  TR("How strongly the wind moves the boy's hair and clothing. Default 100% is as shipped and can look like a storm; 50% is recommended, 30% is calm."), d.boy_wind, 100);
        SliderRow(TR("Tree wind"), s.tree_wind, 0, 200, "%d%%",
                  TR("How strongly the wind moves trees, leaves and ivy. Default 100% is as shipped; 50% looks more natural (recommended), 0% keeps them still."), d.tree_wind, 100);
        SliderRow(TR("Trico feather wind"), s.trico_feathers, 0, 400, "%d%%",
                  TR("How strongly the wind moves Trico's feathers. Default 100% is as shipped; 0% keeps them still."), d.trico_feathers, 100);
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Textures"));
    if (BeginRows("##textures")) {
        Row(TR("Texture LOD bias (DLAA)"));
        int bias = s.lod_bias;
        char bias_text[32];
        std::snprintf(bias_text, sizeof(bias_text), "%+.2f", bias * 0.25f);
        // PS4: the game's own bias (0).
        const Marks bias_marks{Format("%+.2f", d.lod_bias * 0.25f), Format("%+.2f", 0.0f)};
        ImGui::SetNextItemWidth(-ResetWidth(true));
        if (ImGui::SliderInt("##value", &bias, -12, 4, bias_text, ImGuiSliderFlags_AlwaysClamp)) {
            Store(s.lod_bias, std::clamp(bias, -12, 4), true);
        }
        Help(TR("Sharper (below 0) or softer (above 0) scene textures under DLAA; no effect without DLAA. -1.00 is NVIDIA's advice for native resolution. Lower brings out fine detail, mostly on grass (-3.00 has 31% more fine detail than +1.00), but can shimmer in motion."), bias_marks);
        ResetButtons(s.lod_bias, d.lod_bias.load(), std::optional<int>(0), bias_marks);
        ImGui::PopID();
        static const char* const aniso_labels[] = {TR("Game"), "2x", "4x", "8x", "16x"};
        static const int aniso_values[] = {0, 2, 4, 8, 16};
        ChoiceRow(TR("Anisotropic filtering"), s.aniso, aniso_labels, aniso_values, 5,
                  TR("Keeps ground and wall textures sharp at shallow angles. The game uses trilinear and 4x. In our tests (a stone path, a pillar hall) 16x looked the same as Game; it stays on because the cost is very small."), d.aniso, 0);
        static const auto pack_names = [] {
            std::vector<std::string> names{TR("Off (default)")};
            for (const auto& name : TlgSettings::TexturePackNames()) names.push_back(name);
            return names;
        }();
        static const auto pack_labels = [] {
            std::vector<const char*> labels;
            for (const auto& name : pack_names) labels.push_back(name.c_str());
            return labels;
        }();
        static const auto pack_values = [] {
            std::vector<int> values;
            for (int i = 0; i < int(pack_names.size()); ++i) values.push_back(i);
            return values;
        }();
        ChoiceRow(TR("Texture pack"), s.texture_pack, pack_labels.data(), pack_values.data(),
                  int(pack_labels.size()),
                  TR("AI-upscaled versions of the game's textures, made from your own copy of the game (ps4-texturepack-generator, docs/texture-pack.md); the game files are not changed. Switches live; textures appear as they load (a second or two)."), d.texture_pack, 0);
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Color"));
    if (BeginRows("##color")) {
        CheckRow(TR("Color adjustments"), s.color_adjust,
                 TR("Brightness, contrast, saturation and gamma of the final image (the HUD included). SDR only; HDR is left as is. Default on, all neutral (gamma 1); off is the game as shipped. No measurable cost."), d.color_adjust, false);
        ImGui::BeginDisabled(!s.color_adjust);
        FloatSliderRow(TR("Brightness"), s.brightness, G::Brightness, TR("Adds light or shadow evenly; 0 is unchanged."), d.brightness);
        FloatSliderRow(TR("Contrast"), s.contrast, G::Contrast, TR("Spreads tones away from mid gray; 1 is unchanged."), d.contrast);
        FloatSliderRow(TR("Saturation"), s.saturation, G::Saturation, TR("Color intensity: 0 is black and white, 1 is unchanged."), d.saturation);
        FloatSliderRow(TR("Gamma"), s.color_gamma, G::Gamma, TR("Above 1 lightens the midtones, below 1 darkens them; blacks and whites stay. Default 1, the game's own; 0.75 tames the over-lit SDR image outdoors."), d.color_gamma);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Information"));
    if (BeginRows("##image_info")) {
        char text[96];
        std::snprintf(text, sizeof(text), "%d x %d", iw, ih);
        InfoRow(TR("Game image"), text);
        std::snprintf(text, sizeof(text), "%d x %d", ww, wh);
        InfoRow(TR("Windowed"), text);
        InfoRow(TR("Sharpening"), !s.sharpen ? TR("off") : s.rcas_applied ? TR("applied (CAS)") : TlgSettings::AaSharpenedRecently() ? TR("applied (RCAS, in the AA step)") : TR("not applied"));
        ImGui::EndTable();
    }
}

// tlg: tuning tests, all live: the rows from TLG_LAB (tlg_lab.h), not saved; they last until reset
// or the game closes. Settings that prove worth keeping move to the Image tab.
[[maybe_unused]] void LabTab() {
    auto& s = TlgSettings::Get();
    const std::vector<TlgLab::Row> rows = TlgLab::Rows();
    ImGui::SeparatorText(TR("Game values (lab.txt, not saved)"));
    if (rows.empty()) {
        ImGui::TextDisabled("%s", std::getenv("TLG_LAB") ? TR("No rows in the TLG_LAB file.")
                                                         : TR("Start with port\\tools\\jitter\\start.cmd for the lab rows (TLG_LAB)."));
    } else if (ImGui::BeginTable("##lab_rows", 3, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.40f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.44f);
        ImGui::TableSetupColumn("game", ImGuiTableColumnFlags_WidthStretch, 0.16f);
        for (size_t i = 0; i < rows.size(); ++i) {
            const TlgLab::Row& row = rows[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            if (row.active) {
                ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", row.label.c_str());
            } else {
                ImGui::TextUnformatted(row.label.c_str());
            }
            ImGui::TableNextColumn();
            ImGui::PushID(int(i));
            const ImGuiStyle& style = ImGui::GetStyle();
            ImGui::SetNextItemWidth(-(ImGui::CalcTextSize("R").x + style.FramePadding.x * 2 + style.ItemSpacing.x));
            // A "=" row shows the game's value until it is moved.
            float v = row.value;
            if (!row.active && row.mode == '=' && !row.game.empty()) {
                v = std::strtof(row.game.c_str(), nullptr);
            }
            if (ImGui::SliderFloat("##value", &v, row.lo, row.hi, row.format.c_str())) {
                TlgLab::Set(i, v);
            }
            Help(row.help.empty() ? nullptr : row.help.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("R")) {
                TlgLab::Reset(i);
            }
            Help(TR("Back to the game's value."));
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", row.game.empty() ? "?" : row.game.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    if (ImGui::Button(TR("Reset all"))) {
        TlgLab::ResetAll();
        s.lod_bias = -4;
        s.aniso = 16;
        dirty = true;
    }
    Help(TR("Fixed rows back to their defaults, lab rows back to the game's values."));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", TR("Ctrl+click a slider to type a value. The right column is the game's own value (the part the row changes). Rows change the game's objects every 15 frames and follow area changes; pausing stops them."));
    ImGui::PopTextWrapPos();
}

} // namespace TlgOverlay::detail
