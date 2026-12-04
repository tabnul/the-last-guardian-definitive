// SPDX-License-Identifier: GPL-2.0-or-later
#include "tlg_overlay.h"
#include "tlg_overlay_ui.h"
#include "../../src/runtime_menu.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sstream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include "tlg_settings.h"
#include "tlg_lab.h"
#include "tlg_fun.h"
#include "tlg_lang.h"
#include "tlg_extra_icons.h"
#include "tlg_fun_icons.h"
#include "tlg_fun_points.h"
#include "tlg_graphics.h"
#include "tlg_perf_stats.h"
#include "tlg_trophy.h"
extern "C" void runtime_restart(void); // src/probe.c: starts the launch again, ends this process
#include "common/elf_info.h"
#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture (save pictures)
#include "imgui_impl_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"

// DejaVu Sans (Cyrillic), embedded (third_party/fonts, Bitstream Vera license).
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global tlg_font_ttf\n"
    "tlg_font_ttf:\n"
    ".incbin \"" TLG_FONT_PATH "\"\n"
    ".global tlg_font_ttf_end\n"
    "tlg_font_ttf_end:\n"
    ".text\n");
#else
asm(".section .rodata\n"
    ".balign 16\n"
    ".hidden tlg_font_ttf\n"
    ".global tlg_font_ttf\n"
    "tlg_font_ttf:\n"
    ".incbin \"" TLG_FONT_PATH "\"\n"
    ".hidden tlg_font_ttf_end\n"
    ".global tlg_font_ttf_end\n"
    "tlg_font_ttf_end:\n"
    ".previous\n");
#endif
extern "C" const unsigned char tlg_font_ttf[];
extern "C" const unsigned char tlg_font_ttf_end[];

namespace TlgOverlay {

namespace detail {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
std::atomic<bool> menu_open{false};
// tlg: the Fun move bar (F12): Trico's working moves as icons; the mouse goes to it while it is up.
std::atomic<bool> move_bar_open{false};
ImTextureData* move_icons = nullptr; // TlgFunIcons atlas, made on first use (present thread)
// tlg: controller combos (tlg.ini pad_combo_*). pad_mask = buttons held now (PadCombo bits).
u32 pad_mask = 0;
int capture_slot = -1;  // Controls tab: the combo being set (0 quit, 1 menu, 2 QA menu, 3 photo mode,
                        // 4.. one photo mode button, PhotoSlots), -1 = none
u32 capture_mask = 0;   // buttons pressed during the capture
u32 capture_ignore = 0; // buttons already held when the capture started (the click on "Set")
bool quit_key_capture = false; // Controls tab: the next key press becomes the keyboard quit key
std::atomic<bool> screenshot_requested{false}; // Cross in photo mode / Print Screen (TakeScreenshotRequest)
std::atomic<bool> pause_menu_open{false}; // the game's own pause menu is open (PauseMenuUI.lua)
std::atomic<int64_t> quit_hold_start{0}; // steady ms when the quit combo was complete, 0 = not held
constexpr int64_t QuitHoldMs = 2000;     // fixed: the quit combo is always a 2 second hold
bool photo_help_hidden = false; // the photo button help was hidden with its button (until shown again)
std::atomic<u32>* ComboSlot(int slot) {
    auto& s = TlgSettings::Get();
    if (slot >= PhotoSlotFirst) return &(s.*PhotoSlots[slot - PhotoSlotFirst].member);
    return slot == 0 ? &s.combo_quit : slot == 1 ? &s.combo_menu : slot == 2 ? &s.combo_qa : &s.combo_photo;
}

std::atomic<bool> loading{false};
std::atomic<u32> loading_done{0}, loading_total{0};
std::atomic<u32> background_done{0}, background_total{0};
std::atomic<u32> build_done{0}, build_total{0}; // background shader build (shader_prebuild)
bool dirty = false; // settings changed while open: saved on close
std::chrono::steady_clock::time_point aa_label_until{}; // the AA label after F8
int requested_tab = -1; // switch on the next frame (L1/R1, Q/E, menu opened)
// The game's text dialog (SetTextEntry), guarded by imgui_mutex.
bool text_entry_active = false;
std::string text_entry_prompt, text_entry_text;
float base_scale = 1.0f;

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float frame_ms_avg = 0.0f;

void SetOpen(bool value) {
    if (menu_open.exchange(value) == value) {
        return;
    }
    ImGui::GetIO().MouseDrawCursor = value || move_bar_open;
    if (value) {
        requested_tab = TlgSettings::Get().menu_tab;
    }
    if (!value && dirty) {
        dirty = false;
        TlgSettings::Save();
    }
}

// The keyboard quit key in the TlgSettings::QuitKey form: 'a'..'z', '0'..'9', QuitKeyF1 + 1..12, else 0.
uint32_t QuitKeyCode(SDL_Keycode key) {
    if (key >= SDLK_A && key <= SDLK_Z) return uint32_t('a' + (key - SDLK_A));
    if (key >= SDLK_0 && key <= SDLK_9) return uint32_t('0' + (key - SDLK_0));
    if (key >= SDLK_F1 && key <= SDLK_F12) return TlgSettings::QuitKeyF1 + 1 + uint32_t(key - SDLK_F1);
    return 0;
}
uint32_t QuitKeyMods(SDL_Keymod mod) {
    return ((mod & SDL_KMOD_CTRL) ? TlgSettings::QuitModCtrl : 0u) | ((mod & SDL_KMOD_ALT) ? TlgSettings::QuitModAlt : 0u) |
           ((mod & SDL_KMOD_SHIFT) ? TlgSettings::QuitModShift : 0u);
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_Q: return ImGuiKey_Q;
    case SDLK_E: return ImGuiKey_E;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

float PixelDensity(SDL_WindowID id) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    const float density = window ? SDL_GetWindowPixelDensity(window) : 1.0f;
    return density > 0.0f ? density : 1.0f;
}

void Checkbox(const char* label, std::atomic<bool>& value) {
    bool v = value;
    const bool changed = ImGui::Checkbox(label, &v);
    Store(value, v, changed);
}

// A combo over `count` labels storing an index or a value from `values`.
void Choice(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
            int count) {
    int current = 0;
    for (int i = 0; i < count; ++i) {
        if ((values ? values[i] : i) == target.load()) current = i;
    }
    if (ImGui::Combo(label, &current, labels, count)) {
        Store(target, values ? values[current] : current, true);
    }
}

// The note for the item under the mouse or the gamepad/keyboard focus, shown in the footer.
const char* footer_help = nullptr;

std::string footer_text;

void Help(const char* text) {
    if (text && (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())) {
        footer_help = text;
    }
}

void Help(const char* text, const Marks& marks) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused()) {
        footer_text = std::string(TR("Default: ")) + marks.def;
        if (!marks.ps4.empty()) footer_text += " · PS4: " + marks.ps4;
        if (text) (footer_text += '\n') += text;
        footer_help = footer_text.c_str();
    }
}

// The settings as they are without tlg.ini: the defaults the rows show.
const TlgSettings::Values& Defaults() {
    static const TlgSettings::Values defaults{};
    return defaults;
}

std::string OnOff(bool on) {
    return on ? TR("on") : TR("off");
}

std::string ChoiceLabel(const char* const* labels, const int* values, int count, int value) {
    for (int i = 0; i < count; ++i) {
        if ((values ? values[i] : i) == value) return labels[i];
    }
    return std::to_string(value);
}

// The Default and PS4 buttons after a slider: the width to leave for them, then the buttons.
float ResetWidth(bool ps4) {
    const ImGuiStyle& style = ImGui::GetStyle();
    float width = ImGui::CalcTextSize(TR("Default")).x + style.FramePadding.x * 2 + style.ItemSpacing.x;
    if (ps4) width += ImGui::CalcTextSize("PS4").x + style.FramePadding.x * 2 + style.ItemSpacing.x;
    return width;
}

// Two-column rows: the name on the left, the control on the right.
bool BeginRows(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp)) {
        return false;
    }
    ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.52f);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.48f);
    return true;
}

void Row(const char* label) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::PushID(label);
}

void CheckRow(const char* label, std::atomic<bool>& value, const char* help, bool def,
              std::optional<bool> ps4) {
    Row(label);
    Checkbox("##value", value);
    Help(help, {OnOff(def), ps4 ? OnOff(*ps4) : ""});
    ImGui::PopID();
}

void ChoiceRow(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
               int count, const char* help, int def, std::optional<int> ps4) {
    Row(label);
    Choice("##value", target, labels, values, count);
    Help(help, {ChoiceLabel(labels, values, count, def), ps4 ? ChoiceLabel(labels, values, count, *ps4) : ""});
    ImGui::PopID();
}

void InfoRow(const char* label, const char* text) {
    Row(label);
    ImGui::TextDisabled("%s", text);
    ImGui::PopID();
}

void SliderRow(const char* label, std::atomic<int>& value, int lo, int hi, const char* format, const char* help,
               int def, std::optional<int> ps4) {
    Row(label);
    const Marks marks{Format(format, def), ps4 ? Format(format, *ps4) : ""};
    ImGui::SetNextItemWidth(-ResetWidth(ps4.has_value()));
    int v = value;
    if (ImGui::SliderInt("##value", &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) {
        Store(value, std::clamp(v, lo, hi), true);
    }
    Help(help, marks);
    ResetButtons(value, def, ps4, marks);
    ImGui::PopID();
}

void FloatRow(const char* label, std::atomic<float>& value, float lo, float hi, const char* format, const char* help,
              float def) {
    Row(label);
    const Marks marks{Format(format, def), ""};
    ImGui::SetNextItemWidth(-ResetWidth(false));
    float v = value;
    if (ImGui::SliderFloat("##value", &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) {
        Store(value, std::clamp(v, lo, hi), true);
    }
    Help(help, marks);
    ResetButtons(value, def, std::optional<float>(), marks);
    ImGui::PopID();
}

// A float slider over a color range; the game's own value (PS4) is the range's neutral one.
void FloatSliderRow(const char* label, std::atomic<float>& value, const TlgGraphics::ColorRange& range,
                    const char* help, float def) {
    Row(label);
    const Marks marks{Format("%.2f", def), Format("%.2f", range.neutral)};
    ImGui::SetNextItemWidth(-ResetWidth(true));
    float v = value;
    if (ImGui::SliderFloat("##value", &v, range.min, range.max, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
        Store(value, TlgGraphics::ClampColor(range, v), true);
    }
    Help(help, marks);
    ResetButtons(value, def, std::optional<float>(range.neutral), marks);
    ImGui::PopID();
}

const char* UpscalerLabel(int upscaler) {
    switch (upscaler) {
    case TlgSettings::UpscalerFsr3: return "FSR 3.1";
    case TlgSettings::UpscalerFsr4: return "FSR 4";
    case TlgSettings::UpscalerFsr411: return "FSR 4.1.1";
    case TlgSettings::UpscalerTaa: return "TAA";
    case TlgSettings::UpscalerDlss: return "DLSS";
    case TlgSettings::UpscalerXess: return "XeSS";
    default: return "";
    }
}


const Vulkan::Instance* overlay_instance = nullptr; // for the overlay's measurements

// The performance overlay's text with the current settings (also the menu's preview).
std::string OverlayText() {
    namespace P = TlgPerfStats;
    const auto& s = TlgSettings::Get();
    const unsigned items = s.overlay_items;
    if ((items & (P::Gpu | P::Cpu | P::Ram | P::Vram)) && overlay_instance) {
        P::Start(*overlay_instance);
    }
    P::Sample sample = P::Latest();
    sample.fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
    sample.frame_ms = frame_ms_avg;
    sample.upscaler = UpscalerLabel(s.upscaler);
    return P::Format(sample, items, s.overlay_layout == 0);
}


int RestartChanges() {
    const auto& s = TlgSettings::Get();
    return (s.render_resolution != s.startup_render_resolution) + (s.engine_fps != s.startup_engine_fps) +
           (s.deferred_readback != s.startup_deferred_readback) + (s.stale_readback != s.startup_stale_readback) +
           (s.hdr != s.startup_hdr) + (s.preset != s.startup_preset);
}

void Menu() {
    auto& s = TlgSettings::Get();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(760.0f * base_scale, viewport->WorkSize.x * 0.95f),
                                    std::min(680.0f * base_scale, viewport->WorkSize.y * 0.9f)),
                             ImGuiCond_Appearing);
    bool keep_open = true;
    // tlg: the game's own title (param.sfo), not a fixed one, then this port's name (Japanese
    // title removed, user 2026-11-10).
    static const std::string heading = [] {
        const std::string_view title = Common::ElfInfo::Instance().Title();
        const char* app_name = std::getenv("TLG_APP_NAME");
        return std::string(!title.empty() ? title : app_name && *app_name ? app_name : "The Last Guardian") +
               " - The Definitive Edition  (Insert / R3+L2)";
    }();
    if (!ImGui::Begin(heading.c_str(), &keep_open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    footer_help = nullptr;
    constexpr int TabCount = 7; // tlg: Lab tab out of the menu (user 2026-11-05); Trophies (issue #60)
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput) {
        const int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false)
                             ? -1
                             : 0;
        if (step) {
            requested_tab = (s.menu_tab + step + TabCount) % TabCount;
        }
    }
    // Restart row, help box (fixed height) and Close row; a long help text never pushes the
    // "Apply and restart" button out of the window (user 2026-11-07).
    const float help_height = ImGui::GetTextLineHeightWithSpacing() * 5.0f;
    const float footer = ImGui::GetFrameHeightWithSpacing() * 2.0f + help_height + ImGui::GetStyle().ItemSpacing.y * 3.0f;
    if (ImGui::BeginTabBar("##tabs")) {
        static const char* const tabs[TabCount] = {"Overlay", TR("Image"), TR("Performance"),
                                                   TR("Controls"), TR("Extras"),
                                                   "Trico Tricks", TR("Trophies")};
        for (int tab = 0; tab < TabCount; ++tab) {
            const ImGuiTabItemFlags flags = requested_tab == tab ? ImGuiTabItemFlags_SetSelected : 0;
            if (!ImGui::BeginTabItem(tabs[tab], nullptr, flags)) {
                continue;
            }
            if (s.menu_tab != tab && requested_tab < 0) {
                s.menu_tab = tab;
                dirty = true;
            }
            if (ImGui::BeginChild("##body", ImVec2(0, -footer))) {
                switch (tab) {
                case 1: ImageTab(); break;
                case 2: PerformanceTab(); break;
                case 3: ControlsTab(); break;
                case 4: FunTab(); break;
                case 5: TricksTab(); break;
                case 6: TrophiesTab(); break;
                default: OverlayTab(); break;
                }
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (requested_tab >= 0) {
            s.menu_tab = requested_tab;
            dirty = true;
            requested_tab = -1;
        }
        ImGui::EndTabBar();
    }

    ImGui::Separator();
    if (const int changes = RestartChanges()) {
        ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%d change%s need%s a restart (unsaved progress is lost).",
                           changes, changes == 1 ? "" : "s", changes == 1 ? "s" : "");
        ImGui::SameLine();
        ImGui::BeginDisabled(!std::getenv("TLG_RESTART_COMMAND"));
        if (ImGui::Button(TR("Apply and restart"))) {
            // The new launch confirms the options once the game shows; tlg_run.py restores the
            // previous ones if it never does (restart_unconfirmed).
            s.restart_unconfirmed = true;
            TlgSettings::Save();
            runtime_restart();
        }
        ImGui::EndDisabled();
    } else {
        ImGui::NewLine();
    }
    if (ImGui::BeginChild("##help", ImVec2(0, help_height))) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", footer_help ? footer_help : TR("L1 / R1 or Q / E: switch tabs. Settings are saved in tlg.ini."));
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
    const float close_width = ImGui::CalcTextSize(TR("Close")).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - close_width);
    if (ImGui::Button(TR("Close"))) {
        keep_open = false;
    }
    ImGui::End();
    if (!keep_open) {
        SetOpen(false);
    }
}

// The game's text dialog: what is typed, and how to finish (keyboard or controller).
void TextEntryBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.42f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.32f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##text_entry", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", text_entry_prompt.c_str());
    ImGui::Separator();
    ImGui::SetWindowFontScale(1.4f);
    ImGui::Text("%s_", text_entry_text.c_str());
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Separator();
    ImGui::TextDisabled("Keyboard: type, Backspace to erase, Enter = OK, Esc = cancel");
    ImGui::TextDisabled("%s", menu_circle_confirm()
        ? "Controller: Circle (B) = OK, Cross (A) = cancel"
        : "Controller: Cross (A) = OK, Circle (B) = cancel");
    ImGui::End();
}

void LoadingScreen() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x * 0.4f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.0f);
    ImGui::Begin("##loading", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    const u32 done = loading_done, total = loading_total;
    ImGui::SetWindowFontScale(1.6f);
    ImGui::TextUnformatted(total ? "Loading shader cache..." : "Preparing graphics...");
    ImGui::SetWindowFontScale(1.0f);
    if (total) {
        char count[64];
        std::snprintf(count, sizeof(count), "%u / %u (%u%%)", done, total,
                      u32(u64(done) * 100 / total));
        ImGui::ProgressBar(float(done) / float(total), ImVec2(-1.0f, 0.0f), count);
    }
    ImGui::TextDisabled("The first start after an update takes longer.");
    ImGui::End();
}

void FpsCounter() {
    const auto& s = TlgSettings::Get();
    const std::string text = OverlayText();
    if (text.empty()) {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    const int corner = s.overlay_corner;
    const bool right = corner == 1 || corner == 3, bottom = corner >= 2;
    ImGui::SetNextWindowPos(ImVec2(right ? viewport->WorkPos.x + viewport->WorkSize.x - pad : viewport->WorkPos.x + pad,
                                   bottom ? viewport->WorkPos.y + viewport->WorkSize.y - pad : viewport->WorkPos.y + pad),
                            ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(s.overlay_opacity / 100.0f);
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::SetWindowFontScale(s.overlay_scale / 100.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::End();
}

// tlg: Extras > Trust meter (tlg.ini trust_meter: 0 off, 1 always, 2 only in the pause menu). Bottom
// left: the barrel-and-paw icon, "Trust" and 16 steps, the game's own trust level (TlgFun::TrustLevel,
// from GetTrustLevel in the game's Lua).
bool TrustMeterOn() {
    return TlgSettings::Get().trust_meter.load() != 0 && TlgFun::TrustLevel() > 0;
}

void TrustMeter() {
    static ImTextureData* icon_tex = nullptr;
    static bool icon_tried = false;
    if (!icon_tried) {
        icon_tried = true;
        TlgPng::Image image;
        if (TlgPng::DecodeRgba(TlgExtraIcons::TrustPng, sizeof(TlgExtraIcons::TrustPng), image) && !image.rgba.empty()) {
            icon_tex = IM_NEW(ImTextureData)();
            icon_tex->Create(ImTextureFormat_RGBA32, image.width, image.height);
            std::memcpy(icon_tex->GetPixels(), image.rgba.data(), image.rgba.size());
            ImGui::RegisterUserTexture(icon_tex);
        }
    }
    constexpr int steps = 16;
    const int level = std::clamp(TlgFun::TrustLevel(), 0, steps);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float k = viewport->WorkSize.y / 720.0f;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float icon = 34 * k, pad = 8 * k, small = 13 * k, pip_w = 7 * k, pip_h = 9 * k, gap = 2.5f * k;
    const float bar_w = steps * pip_w + (steps - 1) * gap;
    const float box_w = pad * 3 + icon + bar_w;
    const float box_h = pad * 2 + icon;
    float bottom = viewport->WorkPos.y + viewport->WorkSize.y - 24 * k;
    // Above the FPS counter when it sits in this corner.
    if (const ImGuiWindow* w = ImGui::FindWindowByName("##fps");
        w && (w->Active || w->WasActive) && w->Pos.x < viewport->WorkPos.x + box_w + 24 * k &&
        w->Pos.y > viewport->WorkPos.y + viewport->WorkSize.y * 0.5f) {
        bottom = std::min(bottom, w->Pos.y - 8 * k);
    }
    const ImVec2 a(viewport->WorkPos.x + 24 * k, bottom - box_h);
    const ImVec2 b(a.x + box_w, bottom);
    const ImU32 gold = ImGui::GetColorU32(ImVec4(0.95f, 0.78f, 0.42f, 1.0f));
    draw->AddRectFilled(a, b, ImGui::GetColorU32(ImVec4(0.07f, 0.07f, 0.08f, 0.72f)), 10 * k);
    const ImVec2 ia(a.x + pad, a.y + pad);
    if (icon_tex) {
        draw->AddImage(icon_tex->GetTexRef(), ia, ImVec2(ia.x + icon, ia.y + icon));
    }
    const float tx = ia.x + icon + pad;
    char number[16];
    std::snprintf(number, sizeof(number), "%d / %d", level, steps);
    draw->AddText(font, small, ImVec2(tx, ia.y + 1 * k), ImGui::GetColorU32(ImVec4(0.94f, 0.92f, 0.87f, 1)), TR("Trust"));
    const float num_w = font->CalcTextSizeA(small, FLT_MAX, 0, number).x;
    draw->AddText(font, small, ImVec2(tx + bar_w - num_w, ia.y + 1 * k), gold, number);
    const float py = ia.y + icon - pip_h - 1 * k;
    for (int i = 0; i < steps; ++i) {
        const ImVec2 p(tx + i * (pip_w + gap), py);
        if (i < level) {
            draw->AddRectFilled(p, ImVec2(p.x + pip_w, p.y + pip_h), gold, 2 * k);
        } else {
            draw->AddRect(p, ImVec2(p.x + pip_w, p.y + pip_h), ImGui::GetColorU32(ImVec4(0.6f, 0.58f, 0.55f, 0.6f)),
                          2 * k, 0, 1.0f * k);
        }
    }
}

std::string notice_text;
std::chrono::steady_clock::time_point notice_until;

// tlg: photo mode button help, bottom left. Our overlay is drawn after the screenshot copy
// (vk_presenter.cpp), so it never shows in the saved picture.
void PhotoHelpBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + 24.0f * base_scale,
                                   viewport->WorkPos.y + viewport->WorkSize.y - 24.0f * base_scale),
                            ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##photohelp", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    // Sticks on the boy: say so in the title, so the shorter list below makes sense.
    const bool boy = TlgFun::PhotoSticksBoy();
    ImGui::TextUnformatted(boy ? TR("Photo mode: playing as the boy") : TR("Photo mode"));
    ImGui::Separator();
    // Key column as wide as its longest text (packs translate it) plus a clear gap.
    // The buttons as set (Controls tab, tlg.ini pad_photo_*).
    const auto& st = TlgSettings::Get();
    const auto key = [](u32 bits) { return TlgSettings::ComboLabel(bits); };
    const std::string shot_keys = key(st.photo_shot) + " / " + TR("Print Screen");
    const std::string up_down = key(st.photo_down) + " / " + key(st.photo_up);
    const std::string fast_slow = std::string(TR("Hold")) + " " + key(st.photo_fast) + " / " + key(st.photo_slow);
    const std::string help_key = key(st.photo_help);
    const std::string world_key = key(st.photo_world);
    const std::string sticks_key = key(st.photo_sticks);
    const std::string exit_keys = key(st.combo_photo) + " / F9";
    // One fixed list (user 2026-11-16: a list that changed with the sticks looked like a second
    // menu). Sticks on the boy: the camera rows stay, greyed out, as those buttons play the game.
    const char* world_text = TlgFun::PhotoWorldFrozen() ? TR("Let the world run") : TR("Freeze the world");
    struct Row {
        const char* key;
        const char* text;
        bool camera; // greyed out while the sticks are on the boy
    };
    const Row rows[] = {{shot_keys.c_str(), TR("Screenshot"), false},
                        {TR("Left stick"), TR("Fly"), true},
                        {TR("Right stick"), TR("Look around"), true},
                        {up_down.c_str(), TR("Down / up"), true},
                        {fast_slow.c_str(), TR("Fast / slow"), true},
                        {sticks_key.c_str(), TR("Sticks: camera / boy"), false},
                        {world_key.c_str(), world_text, false},
                        {help_key.c_str(), TR("Hide this help"), false},
                        {exit_keys.c_str(), TR("Exit photo mode"), false}};
    float key_w = 0.0f;
    for (const auto& r : rows) key_w = std::max(key_w, ImGui::CalcTextSize(r.key).x);
    const float col = ImGui::GetCursorPosX() + key_w + 32.0f * base_scale;
    for (const auto& r : rows) {
        const bool grey = boy && r.camera;
        if (grey) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextUnformatted(r.key);
        ImGui::SameLine(col);
        ImGui::TextUnformatted(r.text);
        if (grey) ImGui::PopStyleColor();
    }
    ImGui::End();
}

// tlg: the photo mode buttons, once per presented frame. They are read from what the game reads
// (game_buttons: controller, keyboard and mouse after the remaps, so keyboard players keep the
// same keys), with the raw controller (pad_mask) only for buttons the game has no bit for
// (Share, PS). Screenshot and help act on a press; up/down/fast/slow and the invert setting go
// to the camera tick when they change. Our menu open counts as nothing held.
std::atomic<u32> game_buttons{0};
u32 GameBit(u32 sdl_bit) {
    using namespace TlgSettings;
    switch (sdl_bit) {
    case PadCross: return 0x4000; case PadCircle: return 0x2000; case PadSquare: return 0x8000;
    case PadTriangle: return 0x1000; case PadOptions: return 0x8; case PadL3: return 0x2;
    case PadR3: return 0x4; case PadL1: return 0x400; case PadR1: return 0x800; case PadL2: return 0x100;
    case PadR2: return 0x200; case PadUp: return 0x10; case PadDown: return 0x40; case PadLeft: return 0x80;
    case PadRight: return 0x20; case PadTouchpad: return 0x100000; default: return 0;
    }
}
void PhotoPadSync() {
    static int sent = -1; // last state sent, -1 = none (photo mode off)
    static u32 last_actions = ~0u; // shot / help pressed last frame (~0 = wait for a release first)
    if (!TlgFun::PhotoModeOn()) {
        sent = -1;
        last_actions = ~0u;
        return;
    }
    const auto& s = TlgSettings::Get();
    const u32 game = game_buttons;
    const auto held = [&](u32 bit) {
        if (menu_open || !bit) return false;
        const u32 g = GameBit(bit);
        return g ? (game & g) != 0 : (pad_mask & bit) != 0;
    };
    // The press that turned photo mode on is not a screenshot: wait until both are let go.
    // Sticks on the boy: the controller plays the game, so the camera buttons rest (Cross would
    // jump and take a picture); Print Screen still takes one.
    const bool boy = TlgFun::PhotoSticksBoy();
    const u32 actions = (!boy && held(s.photo_shot) ? 1u : 0u) | (held(s.photo_help) ? 2u : 0u) |
                        (held(s.photo_world) ? 4u : 0u) | (held(s.photo_sticks) ? 8u : 0u);
    const u32 pressed = last_actions == ~0u ? 0 : actions & ~last_actions;
    last_actions = last_actions == ~0u && actions ? ~0u : actions;
    if (pressed & 1) screenshot_requested = true;
    if (pressed & 2) photo_help_hidden = !photo_help_hidden;
    // Not under the game's pause menu: there the button belongs to the menu, and the world
    // would run behind it.
    if ((pressed & 4) && !pause_menu_open) TlgFun::PhotoWorldToggle();
    // The boy can only move in a running world: while frozen the switch is blocked with a note,
    // else the camera buttons rest and nothing moves (SteamOS test 2026-11-16, user picked this).
    if ((pressed & 8) && !pause_menu_open) {
        if (!boy && TlgFun::PhotoWorldFrozen()) {
            NoticeLocked(std::string(TR("Let the world run first")) + " (" +
                             TlgSettings::ComboLabel(s.photo_world) + ")",
                         2.5f);
        } else {
            TlgFun::PhotoSticksToggle();
        }
    }
    const bool up = !boy && held(s.photo_up), down = !boy && held(s.photo_down),
               fast = !boy && held(s.photo_fast), slow = !boy && held(s.photo_slow), inv = s.photo_invert_y;
    const int now = up | down << 1 | fast << 2 | slow << 3 | inv << 4;
    if (now != sent) {
        sent = now;
        TlgFun::PhotoPad(up, down, fast, slow, inv);
    }
}

void NoticeBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + 40.0f * base_scale),
                            ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::Begin("##notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::SetWindowFontScale(1.3f);
    ImGui::TextUnformatted(notice_text.c_str());
    ImGui::End();
}

// tlg: the controller button(s) that press the touchpad's left side (the game's own photo mode):
// the launcher's remap (TLG_PAD_MAP touchpad_left=..., runtime_pad.c) or the defaults.
std::string GamePhotoButtons(bool xbox) {
    static const struct { const char* sdl; const char* ps; const char* xbox; } names[] = {
        {"a", "Cross", "A"}, {"b", "Circle", "B"}, {"x", "Square", "X"}, {"y", "Triangle", "Y"},
        {"back", "Share", "View"}, {"start", "Options", "Menu"}, {"guide", "PS", "Xbox"},
        {"leftshoulder", "L1", "LB"}, {"rightshoulder", "R1", "RB"}, {"leftstick", "L3", "LS"},
        {"rightstick", "R3", "RS"}, {"dpup", "Up", "Up"}, {"dpdown", "Down", "Down"},
        {"dpleft", "Left", "Left"}, {"dpright", "Right", "Right"}, {"misc1", "Mute", "Share"},
        {"touchpad", "Touchpad", "Touchpad"},
    };
    std::string mapped;
    if (const char* env = std::getenv("TLG_PAD_MAP")) {
        std::string map = std::string(",") + env;
        for (const char* key : {",touchpad_left=", ",touchpad="}) {
            if (const size_t at = map.find(key); at != std::string::npos) {
                const size_t from = at + std::strlen(key);
                mapped = map.substr(from, map.find(',', from) - from);
                break;
            }
        }
    }
    if (mapped.empty()) return xbox ? "Share" : TR("Touchpad (left)");
    std::string out;
    for (size_t from = 0; from <= mapped.size();) {
        const size_t end = std::min(mapped.find('|', from), mapped.size());
        const std::string name = mapped.substr(from, end - from);
        from = end + 1;
        if (name.empty() || name == "none") continue;
        std::string label = name;
        for (const auto& n : names) {
            if (name == n.sdl) label = xbox ? n.xbox : n.ps;
        }
        out += (out.empty() ? "" : " / ") + label;
    }
    return out;
}

/// tlg: while the game's pause menu is open: the shortcuts with the player's own buttons, as a
/// two-column list (buttons | action) like the photo mode help.
void QuitHintBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y - 40.0f * base_scale),
                            ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##quit_hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::SetWindowFontScale(1.1f);
    const auto& s = TlgSettings::Get();
    // Buttons, then the keyboard key; a combo set to nothing leaves only the key.
    const auto keys = [](u32 combo, const char* key) {
        std::string text = combo ? TlgSettings::ComboLabel(combo) : std::string();
        if (key && *key) text += (text.empty() ? "" : " / ") + std::string(key);
        return text.empty() ? std::string(TR("off")) : text;
    };
    std::string quit = s.combo_quit ? TlgSettings::ComboLabel(s.combo_quit) + " " + TR("(hold 2 s)") : "";
    const std::string quit_key = TlgSettings::QuitKeyLabel(s.quit_key_mods, s.quit_key);
    if (!quit_key.empty()) quit += (quit.empty() ? "" : " / ") + quit_key;
    if (quit.empty()) quit = TR("off");
    // The keyboard keys (1 + Z) reach the QA menu only through the default combo (game pad map).
    const bool qa_keys = s.combo_qa == TlgSettings::PadComboQa;
    const std::pair<std::string, const char*> rows[] = {
        {quit, TR("Quit game")},
        {keys(s.combo_menu, "Insert"), TR("Port menu")},
        {keys(s.combo_photo, "F9"), TR("Photo mode on / off")},
        {keys(s.photo_world, ""), TR("Photo mode: freeze world on / off")},
        {keys(s.photo_sticks, ""), TR("Photo mode: sticks camera / boy")},
        {GamePhotoButtons(TlgSettings::Get().XboxIcons()), TR("Game photo mode")},
        {keys(s.combo_qa, qa_keys ? "1 + Z" : ""), TR("QA menu")},
    };
    ImGui::TextDisabled("%s", TR("Shortcuts"));
    float key_w = 0.0f;
    for (const auto& r : rows) key_w = std::max(key_w, ImGui::CalcTextSize(r.first.c_str()).x);
    const float col = ImGui::GetCursorPosX() + key_w + 32.0f * base_scale;
    for (const auto& r : rows) {
        ImGui::TextUnformatted(r.first.c_str());
        ImGui::SameLine(col);
        ImGui::TextUnformatted(r.second);
    }
    // Always shown, so players learn the QA menu exists.
    ImGui::TextDisabled("%s", TR("QA menu: turn on Level select and QA menu in the launcher first"));
    ImGui::End();
}

void BackgroundLoading() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + pad,
                                   viewport->WorkPos.y + viewport->WorkSize.y - pad),
                            ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.35f);
    ImGui::Begin("##background_loading", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    if (const u32 total = background_total) {
        ImGui::TextDisabled("Loading shader cache %u%%", u32(u64(std::min(background_done.load(), total)) * 100 / total));
    }
    if (const u32 total = build_total) {
        ImGui::TextDisabled(TR("Building shaders %u%%"), u32(u64(std::min(build_done.load(), total)) * 100 / total));
    }
    ImGui::End();
}

} // namespace detail

using namespace detail;

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigNavSwapGamepadButtons = menu_circle_confirm();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "tlg";

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.Colors[ImGuiCol_WindowBg].w = 0.92f;

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(tlg_font_ttf),
                                   int(tlg_font_ttf_end - tlg_font_ttf), 18.0f, &font_config);
    // A language pack in Japanese, Chinese, Korean, ...: DejaVu Sans lacks those characters, so a
    // system font is merged in (ImGui 1.92 loads the characters it draws on demand). Without
    // such a pack too, for the Japanese title in the menu's heading (a Japanese font first).
    {
        bool merged = false;
        for (const auto& extra : TlgLang::ExtraFontCandidates()) {
            if (std::FILE* f = std::fopen(extra.path.c_str(), "rb")) {
                std::fclose(f);
            } else {
                continue;
            }
            ImFontConfig merge_config;
            merge_config.MergeMode = true;
            merge_config.FontNo = extra.face;
            if (io.Fonts->AddFontFromFileTTF(extra.path.c_str(), 18.0f, &merge_config)) {
                std::fprintf(stderr, "[tlg] language pack font: %s (face %d)\n", extra.path.c_str(), extra.face);
                merged = true;
                break;
            }
        }
        if (!merged && TlgLang::NeedsExtraFont()) {
            std::fprintf(stderr, "[tlg] language pack font: none found, set TLG_LANG_FONT=<font file>\n");
        }
    }

    const vk::Instance vk_instance = instance.GetInstance();
    ImGui_ImplVulkan_LoadFunctions(
        instance.ApiVersion(),
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = instance.ApiVersion();
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    // Font atlas plus the save list pictures (up to 33, and a closed list's until freed).
    info.DescriptorPoolSize = 128;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return;
    }
    overlay_instance = &instance;
    initialized = true;
    std::printf("Overlay: menu ready (Insert or R3+L2)\n");
}

void UpdateTextInput(SDL_Window* window) {
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        want = initialized && menu_open && ImGui::GetIO().WantTextInput;
    }
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
}

int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// tlg: tracks the held controller buttons and runs the combos (quit hold, our menu, QA menu).
/// Returns true when the event is used up. Caller holds imgui_mutex.
bool PadEvent(const SDL_Event& event) {
    u32 bit = 0;
    bool down = false;
    if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        if (event.gbutton.button >= 24) {
            return false;
        }
        bit = 1u << event.gbutton.button;
        down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    } else if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        if (event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
            bit = TlgSettings::PadL2;
        } else if (event.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
            bit = TlgSettings::PadR2;
        } else {
            return false;
        }
        down = event.gaxis.value > 16000;
        if (down == ((pad_mask & bit) != 0)) {
            return false; // trigger moved, but stayed on the same side of the threshold
        }
    } else {
        return false;
    }
    const u32 before = pad_mask;
    pad_mask = down ? pad_mask | bit : pad_mask & ~bit;
    if (capture_slot >= 0) {
        capture_ignore &= pad_mask;
        capture_mask |= pad_mask & ~capture_ignore;
        if (!pad_mask && capture_mask) {
            // All released: two or more buttons make the new combo; a single button keeps waiting.
            // A photo mode button is exactly one button; more keeps waiting.
            const int count = __builtin_popcount(capture_mask);
            if (capture_slot >= PhotoSlotFirst ? count == 1 : count >= 2) {
                ComboSlot(capture_slot)->store(capture_mask);
                std::printf("Settings: controller combo %d set to %s\n", capture_slot,
                            TlgSettings::ComboText(capture_mask).c_str());
                dirty = true;
                capture_slot = -1;
            }
            capture_mask = 0;
        }
        return true;
    }
    auto& s = TlgSettings::Get();
    const u32 quit = s.combo_quit;
    if (quit && (pad_mask & quit) == quit) {
        if (!quit_hold_start) {
            quit_hold_start = SteadyMs();
        }
    } else {
        quit_hold_start = 0;
    }
    if (!down) {
        return false;
    }
    // A combo fires when the press completes it (not again while it stays held).
    const auto completes = [&](u32 combo) {
        return combo && (bit & combo) && (pad_mask & combo) == combo && (before & combo) != combo;
    };
    if (completes(s.combo_menu)) {
        SetOpen(!menu_open);
        return true;
    }
    // The default QA combo stays in the game's Lua (works with keyboard keys too).
    if (s.combo_qa != TlgSettings::PadComboQa && completes(s.combo_qa)) {
        TlgFun::ToggleQaMenu();
        return true;
    }
    if (completes(s.combo_photo)) {
        const bool on = !TlgFun::PhotoModeOn();
        TlgFun::PhotoMode(on);
        NoticeLocked(on ? TR("Photo mode on") : TR("Photo mode off"), 2.0f);
        return true;
    }
    return false;
}

/// tlg: the quit hold, once per presented frame: the note while held, the quit after 2 s.
void QuitHoldTick() {
    const int64_t start = quit_hold_start;
    if (!start || TlgQuit::Requested()) {
        return;
    }
    if (SteadyMs() - start >= QuitHoldMs) {
        quit_hold_start = 0;
        Notice(TR("Quitting..."), 10.0f);
        TlgQuit::Request("controller");
    } else {
        Notice(TR("Quitting... (release to cancel)"), 0.2f);
    }
}

bool HandleEvent(const SDL_Event& event) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return false;
    }
    if (PadEvent(event)) {
        return true;
    }
    if ((choice_active || message_active) && !menu_open) {
        return HandleSaveEvent(event);
    }
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        // Controls tab "Set" for the keyboard quit key: the next key press (with its Ctrl / Alt /
        // Shift) becomes the key. Esc cancels; Ctrl, Alt or Shift alone keep waiting.
        if (quit_key_capture && is_open) {
            if (!down || event.key.repeat) return true;
            const SDL_Keycode k = event.key.key;
            if (k == SDLK_ESCAPE) {
                quit_key_capture = false;
                return true;
            }
            if (k == SDLK_LCTRL || k == SDLK_RCTRL || k == SDLK_LALT || k == SDLK_RALT || k == SDLK_LSHIFT ||
                k == SDLK_RSHIFT || k == SDLK_LGUI || k == SDLK_RGUI) {
                return true;
            }
            const uint32_t mods = QuitKeyMods(event.key.mod);
            const uint32_t code = QuitKeyCode(k);
            if (!code || !TlgSettings::QuitKeyAllowed(mods, code)) {
                NoticeLocked(TR("Not this key: use Ctrl or Alt with a letter or number, or an F key."), 3.0f);
                return true;
            }
            auto& settings = TlgSettings::Get();
            settings.quit_key_mods = mods;
            settings.quit_key = code;
            std::printf("Settings: quit key set to %s\n", TlgSettings::QuitKeyText(mods, code).c_str());
            dirty = true;
            quit_key_capture = false;
            return true;
        }
        static const bool capture_key = [] {
            const char* env = std::getenv("TLG_FRAME_CAPTURE_KEY");
            return env && *env == '1';
        }();
        if (down && !event.key.repeat && capture_key && event.key.key == SDLK_F11) {
            Vulkan::FrameCapture::Request();
            return true;
        }
        // tlg: F8 switches between the anti-aliasing choice and the game's own SMAA (saved; the
        // label shows briefly).
        if (down && !event.key.repeat && event.key.key == SDLK_F8) {
            // Switches between Built-in and the last other upscaler (DLSS, else FSR 4, else FSR 3.1).
            static int last_upscaler = -1;
            const int current = TlgSettings::SelectedUpscaler();
            if (current != TlgSettings::UpscalerOff) {
                last_upscaler = current;
                TlgSettings::SetUpscaler(TlgSettings::UpscalerOff);
            } else {
                TlgSettings::SetUpscaler(last_upscaler >= 0 ? last_upscaler : TlgSettings::DefaultAaUpscaler());
            }
            aa_label_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            std::printf("AA: %s (F8)\n", TlgSettings::AaOn() ? TlgSettings::AaModeName(TlgSettings::AaModeOf()) : "game SMAA");
            TlgSettings::Save();
            return true;
        }
        // tlg debug (TLG_JITTER_DEBUG=1): F7 switches the DLAA jitter (not saved), F6 marks a
        // spot: the log gets the draw map and jitter suspects of one frame plus a frame capture.
        static const bool jitter_debug = [] {
            const char* env = std::getenv("TLG_JITTER_DEBUG");
            return env && *env == '1';
        }();
        if (down && !event.key.repeat && jitter_debug && event.key.key == SDLK_F7) {
            auto& settings = TlgSettings::Get();
            settings.jitter = !settings.jitter;
            notice_text = settings.jitter ? "Jitter ON" : "Jitter OFF";
            notice_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            std::printf("Jitter: %s (F7)\n", settings.jitter ? "on" : "off");
            std::fflush(stdout);
            return true;
        }
        if (down && !event.key.repeat && jitter_debug && event.key.key == SDLK_F6) {
            static int marks = 0;
            TlgSettings::Get().jitter_mark = true;
            Vulkan::FrameCapture::Request();
            notice_text = "Mark " + std::to_string(++marks);
            notice_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            std::printf("Jitter mark %d (F6, jitter %s)\n", marks,
                        TlgSettings::Get().jitter ? "on" : "off");
            std::fflush(stdout);
            return true;
        }
        // tlg: F12 shows or hides the Fun move bar; the mouse then picks a move.
        if (down && !event.key.repeat && event.key.key == SDLK_F12) {
            move_bar_open = !move_bar_open;
            io.MouseDrawCursor = is_open || move_bar_open;
            return true;
        }
        // tlg: F9 switches photo mode on and off (the keyboard twin of the photo combo).
        if (down && !event.key.repeat && event.key.key == SDLK_F9) {
            const bool on = !TlgFun::PhotoModeOn();
            TlgFun::PhotoMode(on);
            if (on) {
                SetOpen(false);
            }
            NoticeLocked(on ? TR("Photo mode on") : TR("Photo mode off"), 2.0f);
            return true;
        }
        // tlg: Print Screen saves a screenshot (user/screenshots, PNG at render resolution).
        if (down && !event.key.repeat && event.key.key == SDLK_PRINTSCREEN) {
            screenshot_requested = true;
            return true;
        }
        // tlg: the keyboard quit key (tlg.ini quit_key, default Ctrl+X) quits through the game's own
        // quit (settings and progress saved). Exact Ctrl / Alt / Shift match. Not while the port's
        // menu is open: Ctrl+X cuts text there.
        if (down && !event.key.repeat && !is_open) {
            const auto& settings = TlgSettings::Get();
            const uint32_t code = settings.quit_key;
            if (code && QuitKeyCode(event.key.key) == code && QuitKeyMods(event.key.mod) == settings.quit_key_mods) {
                TlgQuit::Request(TlgSettings::QuitKeyLabel(settings.quit_key_mods, code).c_str());
                return true;
            }
        }
        // tlg: F10 shows or hides the performance overlay (FPS counter) at any time.
        if (down && !event.key.repeat && event.key.key == SDLK_F10) {
            auto& settings = TlgSettings::Get();
            settings.show_fps = !settings.show_fps;
            return true;
        }
        if (down && !event.key.repeat &&
            (event.key.key == SDLK_INSERT || (is_open && event.key.key == SDLK_ESCAPE))) {
            SetOpen(event.key.key == SDLK_INSERT ? !is_open : false);
            return true;
        }
        if (!is_open) {
            return false;
        }
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (event.key.mod & SDL_KMOD_ALT) != 0);
        if (const ImGuiKey key = KeyFromSdl(event.key.key); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const u8 button = event.gbutton.button;
        // The menu combo (default R3+L2) is handled in PadEvent.
        if (!is_open) {
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        return false; // triggers: PadEvent
    }
    case SDL_EVENT_TEXT_INPUT: {
        // Typed characters (Ctrl+click on a slider, a text field): key events alone erase but
        // do not type. SDL sends them while text input is on (UpdateTextInput).
        if (!is_open) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!is_open && !move_bar_open) {
            return false;
        }
        const float density = PixelDensity(event.motion.windowID);
        io.AddMousePosEvent(event.motion.x * density, event.motion.y * density);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!is_open && !move_bar_open) {
            return false;
        }
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        if (button >= 0) {
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!is_open) {
            return false;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

// After "Apply and restart", the new options are kept once the game has shown about ten
// seconds of frames after loading (tlg_run.py restores the previous ones otherwise).
void ConfirmRestart() {
    static u32 frames = 0;
    auto& s = TlgSettings::Get();
    if (!s.restart_unconfirmed || loading || ++frames < 600) {
        return;
    }
    s.restart_unconfirmed = false;
    TlgSettings::Save();
    std::puts("Settings: graphics options confirmed after restart");
}

void SetBackgroundLoading(u32 done, u32 total) {
    background_done = done;
    background_total = total;
}

void SetShaderBuild(u32 done, u32 total) {
    build_done = done;
    build_total = total;
}

void SetLoading(bool active, u32 done, u32 total) {
    loading_done = done;
    loading_total = total;
    loading = active;
}

void SetPauseMenu(bool open) {
    pause_menu_open = open;
}

bool PauseMenuOpen() {
    return pause_menu_open;
}

bool TakeScreenshotRequest() {
    return screenshot_requested.exchange(false);
}

void NoticeLocked(const std::string& text, float seconds) {
    notice_text = text;
    notice_until = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(static_cast<int>(seconds * 1000.0f));
}

void Notice(const std::string& text, float seconds) {
    std::scoped_lock lock{imgui_mutex};
    notice_text = text;
    notice_until = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(static_cast<int>(seconds * 1000.0f));
}

static bool NoticeActive() {
    return std::chrono::steady_clock::now() < notice_until;
}

/// tlg: the AA label (top right), for a moment after F8.
bool AaLabelOn() {
    const auto& s = TlgSettings::Get();
    return s.upscaler != TlgSettings::UpscalerOff && s.upscaler != TlgSettings::UpscalerTaa &&
           std::chrono::steady_clock::now() < aa_label_until;
}

bool Visible() {
    const auto& s = TlgSettings::Get();
    const auto now = std::chrono::steady_clock::now();
    return initialized && (loading || background_total || build_total || menu_open || text_entry_active || choice_active ||
                           message_active || progress_on || now < progress_until || now < toast_until || AaLabelOn() ||
                           NoticeActive() || quit_hold_start != 0 || pause_menu_open ||
                           choice_retiring || s.show_fps || move_bar_open ||
                           TlgFun::PhotoModeOn() || TrophyToastOn() || TrustMeterOn());
}

void SetGameButtons(u32 buttons) {
    game_buttons = buttons;
}

bool CapturesInput() {
    return menu_open || text_entry_active || choice_active || message_active;
}

void SetTextEntry(bool active, const std::string& prompt, const std::string& text) {
    std::scoped_lock lock{imgui_mutex};
    text_entry_active = active;
    text_entry_prompt = prompt;
    text_entry_text = text;
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) {
    // Present interval for the FPS readout (measured also while nothing is drawn).
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
    last_present = now;
    if (ms > 0.0f && ms < 1000.0f) {
        frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
    }
    ConfirmRestart();
    QuitHoldTick();
    if (!Visible()) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    UpdateChoiceTextures();
    MakeMoveIcons();
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (loading) {
        LoadingScreen();
    }
    if (menu_open) {
        Menu();
    }
    if (TlgSettings::Get().show_fps && !menu_open) {
        FpsCounter();
    }
    if ((background_total || build_total) && !loading && !menu_open) {
        BackgroundLoading();
    }
    if (text_entry_active) {
        TextEntryBox();
    }
    if (!menu_open) {
        SaveDialogs();
    }
    if (NoticeActive() && !menu_open) {
        NoticeBox();
    }
    if (TrophyToastOn() && !loading && !TlgFun::PhotoModeOn()) {
        TrophyToastBox();
    }
    if (TrustMeterOn() && !menu_open && !loading && !TlgFun::PhotoModeOn() &&
        (pause_menu_open || TlgSettings::Get().trust_meter.load() == 1)) {
        TrustMeter();
    }
    PhotoPadSync();
    if (TlgFun::PhotoModeOn() && !menu_open && !loading && !photo_help_hidden) {
        PhotoHelpBox();
    }
    if (pause_menu_open && !menu_open && !quit_hold_start) {
        QuitHintBox();
    }
    if (move_bar_open && !menu_open && !loading) {
        MoveBarWindow();
    }
    if (AaLabelOn() && !menu_open) {
        const auto& s = TlgSettings::Get();
        const int aa_mode = TlgSettings::AaModeOf();
        const int mode = s.jitter && TlgSettings::AaModeSupported(aa_mode) ? aa_mode : TlgSettings::AaOff;
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos({size.x - 8.0f, 8.0f}, ImGuiCond_Always, {1.0f, 0.0f});
        ImGui::SetNextWindowBgAlpha(0.6f);
        ImGui::Begin("##aa_label", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
        ImGui::Text("AA: %s  (F8)", mode == TlgSettings::AaOff ? "game SMAA" : TlgSettings::AaModeName(mode));
        ImGui::End();
    }
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        // Font atlas uploads submit to the graphics queue themselves.
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace TlgOverlay
