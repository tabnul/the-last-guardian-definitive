// SPDX-License-Identifier: GPL-2.0-or-later
#include "tlg_overlay.h"
#include "platform/settings/runtime_menu.h"

#include <algorithm>
#include <deque>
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
#include "platform/settings/ray_settings.h"
#include "platform/settings/tlg_settings.h"
#include "arico/vk/ray_device.h"
#include "arico/vk/ray_recorder.h"
#include "arico/vk/shader_build_progress.h"
#include "arico/output/native_vkb_postfx.h" // the SMAA 1x and CAS switches
#include "arico/diag/switch_reader.h"
#include "tlg_lab.h"
#include "tlg_fun.h"
#include "tlg_lang.h"
#include "tlg_extra_icons.h"
#include "tlg_fun_icons.h"
#include "tlg_fun_points.h"
#include "platform/settings/tlg_graphics.h"
#include "tlg_perf_stats.h"
#include "tlg_png.h"
#include "tlg_trophy.h"
extern "C" void runtime_restart(void); // src/probe.c: starts the launch again, ends this process
// src/probe.c, the PC Settings row in the game's Options list: the menu opened from it closed; the
// row's text place (1080p pixels) while its list is on screen.
extern "C" void tlg_door_closed(void);
extern "C" int tlg_door_label(float* x, float* y, int* title);
extern "C" volatile int tlg_door_end_pause; // tlg_lua.cpp: ends the pause menu at its next tick
#include "base/game.h"
#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture (icons, trophy pictures)
#include "imgui_impl_vulkan.h"

// The fonts, embedded (third_party/fonts): Liberation Sans (SIL Open Font License 1.1), the overlay's letters, close to
// the game's own; DejaVu Sans (Bitstream Vera license) behind it for the few signs Liberation Sans lacks (the ✕ and △ of the
// pad buttons), and for the key pictures (tlg_keycaps.cpp).
#ifdef _WIN32
#define TLG_EMBED_FONT(name, path)                                                                                     \
    asm(".section .rdata,\"dr\"\n"                                                                                     \
        ".balign 16\n"                                                                                                 \
        ".global " #name "\n" #name ":\n"                                                                              \
        ".incbin \"" path "\"\n"                                                                                       \
        ".global " #name "_end\n" #name "_end:\n"                                                                      \
        ".text\n")
#else
#define TLG_EMBED_FONT(name, path)                                                                                     \
    asm(".section .rodata\n"                                                                                           \
        ".balign 16\n"                                                                                                 \
        ".hidden " #name "\n.global " #name "\n" #name ":\n"                                                           \
        ".incbin \"" path "\"\n"                                                                                       \
        ".hidden " #name "_end\n.global " #name "_end\n" #name "_end:\n"                                               \
        ".previous\n")
#endif
TLG_EMBED_FONT(tlg_font_ttf, TLG_FONT_PATH);
TLG_EMBED_FONT(tlg_menu_font_ttf, TLG_MENU_FONT_PATH);
#undef TLG_EMBED_FONT
extern "C" const unsigned char tlg_font_ttf[];
extern "C" const unsigned char tlg_font_ttf_end[];
extern "C" const unsigned char tlg_menu_font_ttf[];
extern "C" const unsigned char tlg_menu_font_ttf_end[];

namespace Core::Vkb::Aa {
bool PicturePart(char part); // VKB: native_vkb_aa.h (not included here: it brings the backend's own Vulkan headers)
}

namespace TlgOverlay {

// Notice() for code that already holds imgui_mutex (HandleEvent, PadEvent): Notice() itself
// takes the lock and would block forever there.
void NoticeLocked(const std::string& text, float seconds);

namespace {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
VkFormat overlay_color_format = VK_FORMAT_UNDEFINED; // the colour format the overlay's pipeline draws into (imgui_mutex)
[[maybe_unused]] bool cjk_font_merged = false; // a system font with Japanese characters is in the menu font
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
// Photo mode buttons (tlg.ini pad_photo_*): one button each, capture slots 4 and up.
constexpr int PhotoSlotFirst = 4;
struct PhotoSlot { std::atomic<u32> TlgSettings::Values::*member; u32 fallback; };  // label: TlgFun::PhotoButtonNames
const PhotoSlot PhotoSlots[] = {
    {&TlgSettings::Values::photo_shot, TlgSettings::PadCross},
    {&TlgSettings::Values::photo_up, TlgSettings::PadR2},
    {&TlgSettings::Values::photo_down, TlgSettings::PadL2},
    {&TlgSettings::Values::photo_fast, TlgSettings::PadR1},
    {&TlgSettings::Values::photo_slow, TlgSettings::PadL1},
    {&TlgSettings::Values::photo_help, TlgSettings::PadUp},
    {&TlgSettings::Values::photo_world, TlgSettings::PadDown},
    {&TlgSettings::Values::photo_sticks, TlgSettings::PadLeft},
};
constexpr int PhotoSlotCount = int(std::size(PhotoSlots));
static_assert(std::size(PhotoSlots) == std::size(TlgFun::PhotoButtonNames));
bool photo_help_hidden = false; // the photo button help was hidden with its button (until shown again)
std::atomic<u32>* ComboSlot(int slot) {
    auto& s = TlgSettings::Get();
    if (slot >= PhotoSlotFirst) return &(s.*PhotoSlots[slot - PhotoSlotFirst].member);
    return slot == 0 ? &s.combo_quit : slot == 1 ? &s.combo_menu : slot == 2 ? &s.combo_qa : &s.combo_photo;
}

auto& build_done = Core::Vk::shader_build_done; // the shader build of the start
auto& build_total = Core::Vk::shader_build_total;
bool dirty = false; // settings changed while open: saved on close
bool ray_dirty = false; // the same for the ray tracing values (ray_settings.h), saved when the slider is let go
std::chrono::steady_clock::time_point aa_label_until{}; // the AA label after F8
int requested_tab = -1; // switch on the next frame (L1/R1, Q/E, menu opened)
// The toast in the corner (our dev tools). Guarded by imgui_mutex.
using ToastClock = std::chrono::steady_clock;
ToastClock::time_point toast_since{}, toast_until{};
int toast_kind = 4;
float base_scale = 1.0f;

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float frame_ms_avg = 0.0f;
// Frame generation: every image on screen (real and generated) for the "Frame gen" line; shown while generated images came in the last half second
std::atomic<bool> presenting_generated{false};
std::atomic<const char*> fg_name{""}; ///< the running frame generation and its version ("DLSS", "FSR 3.1.4"), for the "Frame gen" line
std::chrono::steady_clock::time_point last_shown{}, last_generated{};
float shown_ms_avg = 0.0f;
// VKB: the backend's AA of the newest game frame it ran on (NoteBackendAa), and when
std::atomic<const char*> backend_aa_name{nullptr};
std::atomic<std::chrono::steady_clock::rep> backend_aa_at{0};

// The PC Settings row was chosen (game thread): the present thread opens the menu.
std::atomic<bool> door_request{false};
bool door_opened = false; // the open menu came from the row (imgui_mutex)

// The game picture's place in the window (SetPicture, present thread); 0 size = the whole window.
float picture_x = 0.0f, picture_y = 0.0f, picture_w = 0.0f, picture_h = 0.0f;

void SetOpen(bool value) {
    if (menu_open.exchange(value) == value) {
        return;
    }
    if (!value && door_opened) {
        door_opened = false;
        tlg_door_closed();
    }
    ImGui::GetIO().MouseDrawCursor = value || move_bar_open;
    if (value) {
        requested_tab = TlgSettings::Get().menu_tab;
    }
    if (!value && dirty) {
        dirty = false;
        TlgSettings::Save();
    }
    if (!value && ray_dirty) {
        ray_dirty = false;
        RaySettings::Save();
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

// The menu's look, after the game's own menus: dark see-through panel, warm white text, no colour
// accents; the chosen row has a soft light band (MenuGlow), not a box.
constexpr ImVec4 MenuText{0.94f, 0.93f, 0.90f, 1.0f};
constexpr ImVec4 MenuDim{0.66f, 0.65f, 0.61f, 1.0f};
constexpr ImVec4 MenuWarn{0.90f, 0.78f, 0.52f, 1.0f};

constexpr std::pair<ImGuiCol, ImVec4> MenuColors[] = {
        {ImGuiCol_Text, MenuText},
        {ImGuiCol_TextDisabled, MenuDim},
        {ImGuiCol_WindowBg, {0, 0, 0, 0}},
        {ImGuiCol_ChildBg, {0, 0, 0, 0}},
        {ImGuiCol_PopupBg, {0.03f, 0.03f, 0.04f, 0.96f}},
        {ImGuiCol_Border, {1, 1, 1, 0.12f}},
        {ImGuiCol_FrameBg, {1, 1, 1, 0.05f}},
        {ImGuiCol_FrameBgHovered, {1, 1, 1, 0.10f}},
        {ImGuiCol_FrameBgActive, {1, 1, 1, 0.16f}},
        {ImGuiCol_Button, {1, 1, 1, 0.07f}},
        {ImGuiCol_ButtonHovered, {1, 1, 1, 0.14f}},
        {ImGuiCol_ButtonActive, {1, 1, 1, 0.22f}},
        {ImGuiCol_Header, {1, 1, 1, 0.08f}},
        {ImGuiCol_HeaderHovered, {1, 1, 1, 0.14f}},
        {ImGuiCol_HeaderActive, {1, 1, 1, 0.20f}},
        {ImGuiCol_CheckMark, MenuText},
        {ImGuiCol_SliderGrab, {0.94f, 0.93f, 0.90f, 0.65f}},
        {ImGuiCol_SliderGrabActive, MenuText},
        {ImGuiCol_Separator, {1, 1, 1, 0.14f}},
        {ImGuiCol_SeparatorHovered, {1, 1, 1, 0.14f}},
        {ImGuiCol_SeparatorActive, {1, 1, 1, 0.14f}},
        {ImGuiCol_Tab, {0, 0, 0, 0}},
        {ImGuiCol_TabHovered, {1, 1, 1, 0.08f}},
        {ImGuiCol_TabSelected, {1, 1, 1, 0.10f}},
        {ImGuiCol_TabSelectedOverline, {0.94f, 0.93f, 0.90f, 0.85f}},
        {ImGuiCol_TabDimmed, {0, 0, 0, 0}},
        {ImGuiCol_TabDimmedSelected, {1, 1, 1, 0.10f}},
        {ImGuiCol_TabDimmedSelectedOverline, {0.94f, 0.93f, 0.90f, 0.85f}},
        {ImGuiCol_ScrollbarBg, {0, 0, 0, 0}},
        {ImGuiCol_ScrollbarGrab, {1, 1, 1, 0.14f}},
        {ImGuiCol_ScrollbarGrabHovered, {1, 1, 1, 0.24f}},
        {ImGuiCol_ScrollbarGrabActive, {1, 1, 1, 0.32f}},
        {ImGuiCol_TableHeaderBg, {1, 1, 1, 0.05f}},
        {ImGuiCol_TableBorderLight, {1, 1, 1, 0.06f}},
        {ImGuiCol_TableBorderStrong, {1, 1, 1, 0.10f}},
        {ImGuiCol_TableRowBg, {0, 0, 0, 0}},
        {ImGuiCol_TableRowBgAlt, {1, 1, 1, 0.02f}},
        {ImGuiCol_TextSelectedBg, {1, 1, 1, 0.22f}},
        {ImGuiCol_NavCursor, {1, 1, 1, 0.22f}},
        {ImGuiCol_ResizeGrip, {0, 0, 0, 0}},
        {ImGuiCol_ResizeGripHovered, {0, 0, 0, 0}},
        {ImGuiCol_ResizeGripActive, {0, 0, 0, 0}},
};

// The small windows over the game (FPS, notices, move bar, hints, ...) in the menu's look: its
// colours, square corners, no border, the menu panel's dark tone behind them (user 2026-12-06).
void ApplyOverlayStyle(ImGuiStyle& style) {
    for (const auto& [col, value] : MenuColors) style.Colors[col] = value;
    style.Colors[ImGuiCol_WindowBg] = {0.016f, 0.020f, 0.027f, 0.85f};
    style.Colors[ImGuiCol_ChildBg] = {0, 0, 0, 0};
    style.WindowRounding = 0.0f;
    style.ChildRounding = 0.0f;
    style.PopupRounding = 0.0f;
    style.WindowBorderSize = 0.0f;
    style.PopupBorderSize = 0.0f;
    style.FrameRounding = 2.0f;
    style.GrabRounding = 2.0f;
    style.TabRounding = 0.0f;
    style.ScrollbarRounding = 0.0f;
}

int PushMenuStyle(float k) {
    const auto& colors = MenuColors;
    for (const auto& [col, value] : colors) ImGui::PushStyleColor(col, value);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(44.0f * k, 34.0f * k));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.0f * k);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 2.0f * k);
    ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * k);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * k, 5.0f * k));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f * k, 8.0f * k));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * k, 6.0f * k));
    ImGui::PushStyleVar(ImGuiStyleVar_SeparatorTextPadding, ImVec2(8.0f * k, 10.0f * k));
    return int(std::size(colors)) | (13 << 16);
}

void PopMenuStyle(int pushed) {
    ImGui::PopStyleVar(pushed >> 16);
    ImGui::PopStyleColor(pushed & 0xffff);
}

// The chosen row's light band. Help() records the focused (else hovered) row of this frame, in
// the body's own coordinates; the next frame draws it before the rows (so it lies behind them).
ImGuiID glow_window = 0;
float glow_top = 0.0f, glow_bottom = -1.0f;            // drawn this frame
float glow_next_top = 0.0f, glow_next_bottom = -1.0f;  // seen this frame
bool glow_next_focused = false;
float row_top = -1.0f;                                 // screen y of the current Row()

void GlowSeen(bool focused) {
    if (!focused && glow_next_focused) return;
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (!window || window->ID != glow_window) return;
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    const float pad = ImGui::GetStyle().CellPadding.y;
    float top = lo.y - pad;
    if (row_top >= 0.0f && row_top <= lo.y && lo.y - row_top < ImGui::GetFrameHeight() * 2.5f) {
        top = row_top;
    }
    const float base = window->Pos.y - window->Scroll.y;
    glow_next_top = top - base;
    glow_next_bottom = hi.y + pad - base;
    glow_next_focused = focused;
}

void MenuGlow(float k) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    glow_window = window->ID;
    if (glow_bottom > glow_top) {
        const float base = window->Pos.y - window->Scroll.y;
        const float x0 = window->Pos.x, x1 = x0 + window->Size.x * 0.9f;
        const float y0 = base + glow_top, y1 = base + glow_bottom;
        ImDrawList* dl = window->DrawList;
        const ImU32 band = IM_COL32(255, 246, 225, 40), line = IM_COL32(255, 246, 225, 70), clear = IM_COL32(255, 246, 225, 0);
        dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), band, clear, clear, band);
        dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y0 + 1.0f), line, clear, clear, line);
        dl->AddRectFilledMultiColor(ImVec2(x0, y1 - 1.0f), ImVec2(x1, y1), line, clear, clear, line);
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + 3.0f * k, y1), IM_COL32(255, 250, 240, 210));
    }
}

// Left / right on the focused value (controller d-pad or left stick, keyboard arrows): -1, +1 or 0.
// The keys then belong to the value, so they do not move the focus sideways (to Default / PS4).
int StepDir(bool repeat = true) {
    if (!ImGui::IsItemFocused() || ImGui::GetIO().WantTextInput ||
        (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled)) {
        return 0;
    }
    static constexpr ImGuiKey left[] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_LeftArrow};
    static constexpr ImGuiKey right[] = {ImGuiKey_GamepadDpadRight, ImGuiKey_RightArrow};
    const ImGuiID id = ImGui::GetItemID();
    int dir = 0;
    for (const ImGuiKey key : left) {
        ImGui::SetKeyOwner(key, id);
        if (ImGui::IsKeyPressed(key, repeat)) dir = -1;
    }
    for (const ImGuiKey key : right) {
        ImGui::SetKeyOwner(key, id);
        if (ImGui::IsKeyPressed(key, repeat)) dir = 1;
    }
    return dir;
}

// The neighbouring choice in `dir` that `ok` allows, or -1.
template <typename Ok>
int StepPick(int dir, int current, int count, Ok ok) {
    for (int i = current + dir; dir && i >= 0 && i < count; i += dir) {
        if (ok(i)) return i;
    }
    return -1;
}
int StepPick(int dir, int current, int count) {
    return StepPick(dir, current, count, [](int) { return true; });
}

// ImGui's value widgets plus left / right (StepDir).
bool StepCheckbox(const char* label, bool* v) {
    bool changed = ImGui::Checkbox(label, v);
    if (StepDir(false)) {
        *v = !*v;
        changed = true;
    }
    return changed;
}
bool StepCombo(const char* label, int* current, const char* const items[], int count) {
    bool changed = ImGui::Combo(label, current, items, count);
    if (const int i = StepPick(StepDir(), *current, count); i >= 0) {
        *current = i;
        changed = true;
    }
    return changed;
}
bool StepSliderInt(const char* label, int* v, int lo, int hi, const char* format = "%d", ImGuiSliderFlags flags = 0) {
    bool changed = ImGui::SliderInt(label, v, lo, hi, format, flags);
    if (const int dir = StepDir()) {
        *v = std::clamp(*v + dir, lo, hi);
        changed = true;
    }
    return changed;
}
bool StepSliderFloat(const char* label, float* v, float lo, float hi, const char* format = "%.3f",
                     ImGuiSliderFlags flags = 0) {
    bool changed = ImGui::SliderFloat(label, v, lo, hi, format, flags);
    if (const int dir = StepDir()) {
        *v = std::clamp(*v + dir * (hi - lo) / 100.0f, lo, hi);
        changed = true;
    }
    return changed;
}

// Marks the settings dirty when a widget changed them.
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        dirty = true;
    }
}

void Checkbox(const char* label, std::atomic<bool>& value) {
    bool v = value;
    const bool changed = StepCheckbox(label, &v);
    Store(value, v, changed);
}

// A combo over `count` labels storing an index or a value from `values`.
void Choice(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
            int count) {
    int current = 0;
    for (int i = 0; i < count; ++i) {
        if ((values ? values[i] : i) == target.load()) current = i;
    }
    if (StepCombo(label, &current, labels, count)) {
        Store(target, values ? values[current] : current, true);
    }
}

// The note for the item under the mouse or the gamepad/keyboard focus, shown in the footer.
const char* footer_help = nullptr;

std::string footer_text;

// Menu text in the language pack in use (tlg_lang.h), English without one.
inline const char* TR(const char* en) { return TlgLang::Tr(en); }

void Help(const char* text) {
    const bool focused = ImGui::IsItemFocused();
    if (focused || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        GlowSeen(focused);
        if (text) footer_help = text;
    }
}

// tlg: a row's default and its value on PS4, shown above its note. No PS4 value: not a PS4 setting
// or not known.
struct Marks {
    std::string def, ps4;
};

void Help(const char* text, const Marks& marks) {
    const bool focused = ImGui::IsItemFocused();
    if (focused || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        GlowSeen(focused);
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

template <typename T>
std::string Format(const char* format, T value) {
    char text[48];
    std::snprintf(text, sizeof(text), format, value);
    return text;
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

template <typename T>
void ResetButtons(std::atomic<T>& value, T def, std::optional<T> ps4, const Marks& marks) {
    ImGui::SameLine();
    if (ImGui::SmallButton(TR("Default"))) Store(value, def, true);
    Help(TR("Back to the default."), marks);
    if (ps4) {
        ImGui::SameLine();
        if (ImGui::SmallButton("PS4")) Store(value, *ps4, true);
        Help(TR("Back to the value on PS4."), marks);
    }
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
    row_top = ImGui::GetCursorScreenPos().y - ImGui::GetStyle().CellPadding.y;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::PushID(label);
}

void CheckRow(const char* label, std::atomic<bool>& value, const char* help, bool def,
              std::optional<bool> ps4 = std::nullopt) {
    Row(label);
    Checkbox("##value", value);
    Help(help, {OnOff(def), ps4 ? OnOff(*ps4) : ""});
    ImGui::PopID();
}

void ChoiceRow(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
               int count, const char* help, int def, std::optional<int> ps4 = std::nullopt) {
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
               int def, std::optional<int> ps4 = std::nullopt) {
    Row(label);
    const Marks marks{Format(format, def), ps4 ? Format(format, *ps4) : ""};
    ImGui::SetNextItemWidth(-ResetWidth(ps4.has_value()));
    int v = value;
    if (StepSliderInt("##value", &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) {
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
    if (StepSliderFloat("##value", &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) {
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
    if (StepSliderFloat("##value", &v, range.min, range.max, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
        Store(value, TlgGraphics::ClampColor(range, v), true);
    }
    Help(help, marks);
    ResetButtons(value, def, std::optional<float>(range.neutral), marks);
    ImGui::PopID();
}

// Display > Resolution (issue 368): the output size for the next start, so a start without the
// launcher's window (Steam Deck, RecompLauncher's direct start) can change it too. The launcher's
// resolution patch sets the size at start, under both engines; the pick waits in tlg.ini until the
// launcher takes it (TlgSettings::ResolutionPending, tlg_run.load_settings).
void ResolutionRow() {
    namespace G = TlgGraphics;
    auto& s = TlgSettings::Get();
    static const std::vector<std::string> labels = [] {
        std::vector<std::string> out;
        for (const std::string_view size : G::OutputSizes) {
            int w = 0, h = 0;
            std::sscanf(std::string(size).c_str(), "%dx%d", &w, &h);
            const float ratio = float(w) / float(h);
            out.push_back(std::to_string(w) + " x " + std::to_string(h) +
                          (ratio > 3.4f ? " (32:9)" : ratio > 2.2f ? " (21:9)" : ratio > 1.7f ? " (16:9)" : " (16:10)"));
        }
        out.push_back(TR("Custom"));
        return out;
    }();
    const int count = int(labels.size());
    const int running = s.startup_resolution;
    const int shown = s.resolution >= 0 ? s.resolution.load() : running;
    int ow = 0, oh = 0;
    TlgSettings::OutputSize(ow, oh);
    const std::string now = std::to_string(ow) + " x " + std::to_string(oh);
    Row(TR("Resolution (requires restart)"));
    if (!ImGui::BeginCombo("##value", shown >= 0 ? labels[shown].c_str() : now.c_str())) {
        if (const int i = StepPick(StepDir(), shown, count); i >= 0) Store(s.resolution, i, true);
    } else {
        for (int i = 0; i < count; ++i) {
            if (ImGui::Selectable(labels[i].c_str(), i == shown) && i != shown) Store(s.resolution, i, true);
        }
        ImGui::EndCombo();
    }
    static std::string help;
    help = TR("The size of the picture the game draws. Set at start: changing it needs Apply and restart (or applies at the next start). Smaller is faster; on a Steam Deck connected to a TV, 1280 x 720 (16:9) fits the TV and runs best. 21:9 and 32:9 widen the view; 32:9 is experimental.");
    help += std::string(" ") + TR("Now:") + " " + now + ".";
    if (const char* forced = Core::Diag::Raw("TLG_RESOLUTION"); forced && forced[0]) {
        help += std::string(" ") + TR("TLG_RESOLUTION is set outside the game and wins at the next start:") + " " + forced + ".";
    }
    Help(help.c_str(), {labels[1], labels[1]});
    ImGui::PopID();
    if (shown != G::CustomResolution) return;
    // The player's own width and height (public issue 234): typed, or in steps with the buttons and the pad.
    const auto side = [&s](const char* label, std::atomic<int>& value, bool is_width) {
        static int typed[2];
        static bool typing[2];
        const int slot = is_width ? 0 : 1;
        if (!typing[slot]) typed[slot] = value;
        Row(label);
        ImGui::InputInt("##value", &typed[slot], 2, 100);
        typing[slot] = ImGui::IsItemActive();
        const int dir = StepDir();
        typed[slot] += dir * 2;
        if (!typing[slot] && typed[slot] != value) { // not while typing: a half typed number is no size
            const G::CustomSize size = G::ClampCustomSize(is_width ? typed[slot] : s.custom_width.load(),
                                                          is_width ? s.custom_height.load() : typed[slot]);
            Store(s.custom_width, size.width, true);
            Store(s.custom_height, size.height, true);
            Store(s.resolution, G::CustomResolution, true);
        }
        Help(TR("Your own picture size, for a screen that is not in the list, such as a phone or tablet you stream to. Type the width and height of that screen in pixels. Shapes from 5:4 to 32:9 work; a size outside the limits becomes the nearest one that fits. Shapes that are not in the list are experimental."));
        ImGui::PopID();
    };
    side(TR("Custom width"), s.custom_width, true);
    side(TR("Custom height"), s.custom_height, false);
}

std::mutex stats_device_mutex;
std::mutex no_queue_mutex; // until the presenter hands over the graphics queue's lock (SetQueueMutex)
std::atomic<std::mutex*> queue_mutex{&no_queue_mutex};
std::optional<TlgPerfStats::Device> stats_device; // for the overlay's measurements (SetStatsDevice)

// 1% low: the present intervals of the last 10 s; the slowest 1% of them, averaged, as a frame rate (recomputed twice a second)
std::deque<std::pair<std::chrono::steady_clock::time_point, float>> low1_frames;
std::mutex low1_mutex;
float low1_fps = -1.0f;
std::chrono::steady_clock::time_point low1_computed{};

void NoteFrameTime(std::chrono::steady_clock::time_point now, float ms) {
    std::scoped_lock lock{low1_mutex};
    low1_frames.emplace_back(now, ms);
    while (!low1_frames.empty() && now - low1_frames.front().first > std::chrono::seconds(10)) {
        low1_frames.pop_front();
    }
    if (now - low1_computed < std::chrono::milliseconds(500)) {
        return;
    }
    low1_computed = now;
    if (low1_frames.size() < 100) {
        low1_fps = -1.0f; // under 100 frames there is no slowest 1%
        return;
    }
    std::vector<float> times;
    times.reserve(low1_frames.size());
    for (const auto& frame : low1_frames) {
        times.push_back(frame.second);
    }
    const size_t slowest = std::max<size_t>(1, times.size() / 100);
    std::nth_element(times.begin(), times.begin() + slowest, times.end(), std::greater<float>());
    double sum = 0.0;
    for (size_t i = 0; i < slowest; ++i) {
        sum += times[i];
    }
    low1_fps = sum > 0.0 ? float(1000.0 * double(slowest) / sum) : -1.0f;
}

float Low1Fps() {
    std::scoped_lock lock{low1_mutex};
    return low1_fps;
}

// The performance overlay's text with the current settings (also the menu's preview).
std::string OverlayText() {
    namespace P = TlgPerfStats;
    const auto& s = TlgSettings::Get();
    const unsigned items = s.overlay_items;
    if (items & (P::Gpu | P::Cpu | P::Ram | P::Vram)) {
        std::scoped_lock lock{stats_device_mutex};
        if (stats_device) {
            P::Start(*stats_device);
        }
    }
    P::Sample sample = P::Latest();
    sample.fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
    sample.low1_fps = Low1Fps();
    if (shown_ms_avg > 0.0f && std::chrono::steady_clock::now() - last_generated < std::chrono::milliseconds(500)) {
        sample.fg_fps = 1000.0f / shown_ms_avg;
        sample.fg_name = fg_name.load(std::memory_order_relaxed);
    }
    sample.frame_ms = frame_ms_avg;
    // The AA that ran (not the stored choice: it may hand over to another one, or run none).
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const char* name = backend_aa_name.load(std::memory_order_acquire);
    const auto age = std::chrono::steady_clock::duration(now - backend_aa_at.load(std::memory_order_relaxed));
    sample.upscaler = name != nullptr && age < std::chrono::milliseconds(500) ? name : "";
    return P::Format(sample, items, s.overlay_layout == 0);
}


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
    const bool preset_open = ImGui::BeginCombo("##value", current < 0 ? TR("Custom") : PresetLabel(current, names[current]));
    if (!preset_open) {
        if (const int i = StepPick(StepDir(), current, int(names.size())); i >= 0) {
            TlgSettings::ApplyGraphicsPreset(i);
            dirty = true;
        }
    } else {
        for (int i = 0; i < int(names.size()); ++i) {
            if (ImGui::Selectable(PresetLabel(i, names[i]), i == current)) {
                TlgSettings::ApplyGraphicsPreset(i);
                dirty = true;
            }
        }
        ImGui::EndCombo();
    }
    Help(TR("Switches all settings on this tab and the texture pack at once, live. Stock is the game as shipped; Recommended is the default; Low-end PC is Stock with Lite shadows and 1024 shadow maps, for older or weaker PCs. Your own presets are files in the presets folder, also listed in the launcher."));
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

// NVIDIA Reflex (arico/output/vkb_reflex.h; tlg.ini nvidia_reflex, live). The row says what really runs: Not available on a card or driver
// without it, and On while DLSS frame generation holds it on (the stored Off comes back when frame generation is off).
void NvidiaReflexRow() {
    auto& s = TlgSettings::Get();
    const auto& d = Defaults();
    static const char* const plain[] = {TR("Off"), TR("On"), TR("On + Boost")};
    static const int values[] = {0, 1, 2};
    static const char* const what = TR("The game waits just long enough that it does not run ahead of the graphics card: it reads your input later, "
                                       "so the picture answers sooner. On + Boost also keeps the card's clock up. Changes apply at once.");
    if (s.nvidia_reflex_supported == 0) {
        Row(TR("NVIDIA Reflex"));
        ImGui::BeginDisabled();
        int none = 0;
        static const char* const unavailable[] = {TR("Not available")};
        StepCombo("##value", &none, unavailable, 1);
        ImGui::EndDisabled();
        static std::string help;
        help = std::string(what) + ' ' + TR("Not available here: it needs an NVIDIA graphics card and driver with NVIDIA Reflex.");
        Help(help.c_str(), {ChoiceLabel(plain, values, 3, d.nvidia_reflex), ""});
        ImGui::PopID();
        return;
    }
    // DLSS frame generation runs Reflex itself (it needs it): a stored Off shows as On then
    const bool held = s.nvidia_reflex == 0 && s.nvidia_reflex_running > 0;
    const char* const labels[] = {held ? TR("On (frame generation)") : plain[0], plain[1], plain[2]};
    static std::string help;
    help = std::string(what) + ' ' + TR("NVIDIA cards only.");
    if (held) {
        help += ' ';
        help += TR("On now: DLSS frame generation needs it and keeps it on. Your choice Off applies again when frame generation is off.");
    }
    Row(TR("NVIDIA Reflex"));
    Choice("##value", s.nvidia_reflex, labels, values, 3);
    Help(help.c_str(), {ChoiceLabel(plain, values, 3, d.nvidia_reflex), ""});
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
        ResolutionRow();
        CheckRow("VSync", s.vsync, TR("Waits for the monitor: no tearing, a little more input delay."), d.vsync);
        CheckRow("HDR", s.hdr,
                 TR("The game's own HDR10 output, used when HDR is on in Windows display settings. Applies after a restart."), d.hdr);
        // The FSR version that runs (vkb_fsr_fg.cpp).
        static const char* const fg_labels[] = {TR("Off"), "DLSS", "FSR 3.1.4"};
        static const int fg_values[] = {0, 1, 2};
        // tlg: greyed out and shown as Off while the game runs at 30 FPS (launch mode or Frame
        // rate limit): the game treats it as off then (TlgSettings::EffectiveFrameGeneration) and
        // the stored choice comes back with a higher rate. DLSS alone is greyed on a card without
        // DLSS frame generation.
        {
            // Followed live (native_vkb_dlss_glue.cpp LiveFgSwitch); greyed with TLG_VKB_FG_LIVE=0.
            static const bool fg_live = Core::Diag::On("TLG_VKB_FG_LIVE", true);
            const bool blocked = TlgSettings::FrameGenerationBlocked();
            const bool dlss_fg = s.dlss_fg_supported != 0;
            const int stored = s.frame_generation;
            const int shown = blocked || (stored == 1 && !dlss_fg) ? 0 : stored;
            static std::string fg_help;
            fg_help = TR("Shows one made-up image between two game frames: smoother motion, a little more input delay. DLSS needs NVIDIA RTX 40 or newer; FSR is not tied to one brand.");
            fg_help += ' ';
            fg_help += blocked ? TR("Off now: the game runs at 30 FPS (frame rate mode or Frame rate limit), too low for frame generation. Your choice comes back at a higher frame rate.")
                               : TR("With VSync on, the screen's refresh rate must be at least twice the game's frame rate.");
            fg_help += ' ';
            fg_help += TR("It works on top of an anti-aliasing (DLAA, FSR or TAA) or an upscaler: it uses their depth and motion.");
            Row(TR("Frame generation"));
            ImGui::BeginDisabled(blocked || !fg_live);
            const bool fg_open = ImGui::BeginCombo("##value", fg_labels[shown]);
            if (!fg_open) {
                if (const int i = StepPick(StepDir(), shown, 3, [&](int i) { return i != 1 || dlss_fg; }); i >= 0) {
                    Store(s.frame_generation, fg_values[i], true);
                }
            } else {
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
        NvidiaReflexRow();
        ImGui::EndTable();
    }
    // tlg: only spatial filters on the final image. The temporal upscalers (FSR 3/4, DLSS) work on
    // the scene color, so they are not offered here.
    ImGui::SeparatorText(TR("Sharpening"));
    // The anti-aliasing step's own RCAS, else CAS in the presenter (vkb_postfx.h); greyed with TLG_VKB_CAS=0.
    ImGui::BeginDisabled(!Core::Vkb::PostFx::CasSwitch());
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
            if (StepSliderFloat("##value", &pct, 0.0f, 400.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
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
    ImGui::EndDisabled();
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
        const int upscaler = S::SelectedUpscaler();
        const int preset = std::clamp(s.preset.load(), 0, int(S::UltraPerformance));
        int method = MethodOff;
        if (preset == S::NativeAA || upscaler == S::UpscalerTaa) {
            method = MethodOff;  // TAA always runs at native size (RenderPreset)
        } else {
            for (int i = MethodBuiltIn; i < MethodCount; ++i) {
                if (method_upscalers[i] == upscaler) method = i;
            }
        }
        // Greyed with TLG_VKB_UPSCALE=0 (the game then draws at the output size, native_vkb_aa.h UpscalePs).
        static const bool upscale_on = Core::Diag::On("TLG_VKB_UPSCALE", true);
        ImGui::BeginDisabled(!upscale_on);
        Row(TR("Upscale method"));
        const auto method_supported = [&](int i) {
            return (i != MethodDlss || s.dlss_supported) && (i != MethodFsr4 || s.fsr4_supported) &&
                   (i != MethodXess || s.xess_supported);
        };
        const auto pick_method = [&](int i) {
            if (i == MethodOff) {
                s.preset = S::NativeAA;
            } else {
                if (method == MethodOff) s.preset = S::Quality;
                S::SetUpscaler(method_upscalers[i]);
            }
            dirty = true;
        };
        if (!ImGui::BeginCombo("##value", method_labels[method])) {
            if (const int i = StepPick(StepDir(), method, MethodCount, method_supported); i >= 0) pick_method(i);
        } else {
            for (int i = 0; i < MethodCount; ++i) {
                ImGui::BeginDisabled(!method_supported(i));
                if (ImGui::Selectable(method_labels[i], i == method) && i != method) pick_method(i);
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
        if (!ImGui::BeginCombo("##value", method == MethodOff ? "" : quality_labels[preset])) {
            if (const int i = StepPick(StepDir(), preset, S::UltraPerformance + 1, [](int i) { return i >= S::Quality; });
                i >= 0 && method != MethodOff) {
                s.preset = i;
                dirty = true;
            }
        } else {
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
        ImGui::EndDisabled();
        // Off: no anti-aliasing at all (the game's SMAA cleared too, user 2026-11-22); Game's own:
        // the game's SMAA only. Both are upscaler Off, told apart by game_smaa.
        static const char* const aa_labels[] = {TR("Off"), TR("Game's own (SMAA)"), "DLAA (NVIDIA)", "FSR 3.1",
                                                "FSR 4", "TAA", "XeSS Native AA"};
        static const int aa_values[] = {S::UpscalerOff, S::UpscalerOff, S::UpscalerDlss, S::UpscalerFsr3,
                                        S::UpscalerFsr4, S::UpscalerTaa, S::UpscalerXess};
        constexpr int aa_count = int(std::size(aa_values));
        constexpr int aa_game = 1;
        // The choice is followed live (native_vkb_aa.cpp FollowMenu); with an upscale method it switches the
        // upscaler (issue 188). TLG_VKB_AA_LIVE=0: free only with method Off, else it shows Off, greyed out.
        static const bool aa_live = Core::Diag::On("TLG_VKB_AA_LIVE", true);
        const bool aa_free = method == MethodOff || aa_live;
        int aa_index = 0;
        for (int i = aa_game + 1; i < aa_count && aa_free; ++i) {
            if (aa_values[i] == upscaler) aa_index = i;
        }
        if (aa_free && upscaler == S::UpscalerOff && s.game_smaa) aa_index = aa_game;
        Row(TR("Anti-aliasing"));
        ImGui::BeginDisabled(!aa_free);
        const auto aa_supported = [&](int i) {
            return (aa_values[i] != S::UpscalerDlss || s.dlss_supported) &&
                   (aa_values[i] != S::UpscalerFsr4 || s.fsr4_supported) &&
                   (aa_values[i] != S::UpscalerXess || s.xess_supported);
        };
        const auto pick_aa = [&](int i) {
            S::SetUpscaler(aa_values[i]);
            if (i == 0) s.game_smaa = false;
            dirty = true;
        };
        if (!ImGui::BeginCombo("##value", aa_labels[aa_index])) {
            if (const int i = StepPick(StepDir(), aa_index, aa_count, aa_supported); i >= 0) pick_aa(i);
        } else {
            for (int i = 0; i < aa_count; ++i) {
                ImGui::BeginDisabled(!aa_supported(i));
                if (ImGui::Selectable(aa_labels[i], i == aa_index) && i != aa_index) pick_aa(i);
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        Help(TR("Smooths jagged edges. Yours to choose with Upscale method Off; an upscaler does its own. DLAA (NVIDIA RTX cards) and FSR 4 (any recent card) are the sharpest, XeSS Native AA (any recent card, Windows only) is close, FSR 3.1 runs on any card, TAA is lighter and softer. Game's own keeps only the game's SMAA, Off smooths nothing."),
             {s.dlss_supported ? "DLAA (NVIDIA)" : aa_labels[s.fsr4_supported ? 4 : 3], ""});
        ImGui::PopID();
        ImGui::BeginDisabled(!Core::Vkb::PostFx::SmaaSwitch()); // TLG_VKB_SMAA=0 (vkb_postfx.h)
        CheckRow("SMAA 1x", s.smaa,
                 TR("Smooths jagged edges (feathers, grass, railings) on the final image. The game draws its HUD and subtitles into the same image, so text edges are smoothed too. About 0.2 to 0.4 ms per frame at 1080p (RTX 2060)."), d.smaa, false);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Enhancements"));
    if (BeginRows("##enhancements")) {
        // The engine's own shadowMapSize setting (native_scene_cull.cpp ShadowMapSize). 1024 halves the
        // game's size for weak graphics chips (issue 373).
        static const char* const shadow_labels[] = {TR("Low (1024)"), TR("Medium (2048)"), TR("High (4096)")};
        static const int shadow_values[] = {0, 1, 2};
        ChoiceRow(TR("Shadow resolution"), s.shadow_scale, shadow_labels, shadow_values, 3,
                  TR("Draws the shadow maps at half or 2x the game's 2048x2048 (default: Medium). Low is for weak graphics chips such as the Steam Deck: a few % more FPS (3 to 11% measured on an AMD laptop chip, the most at low render sizes), softer shadows, and small shadows (grass, hands) fade. High looks slightly better, with a bit less shimmer of tree and leaf shadows, and uses up to about 0.5 GB of video memory. With 8 GB of video memory or less keep Medium or lower: running out causes stutter and crashes."), d.shadow_scale, 1);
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
        static const char* const lite_labels[] = {TR("Off (default)"), TR("On (lighter)")};
        static const int lite_values[] = {0, 1};
        ChoiceRow(TR("Lite shadows"), s.shadow_lite, lite_labels, lite_values, 2,
                  TR("Leaves out the closest of the game's four shadow layers, as the game itself does in some areas. A few % more FPS on older CPUs and the Steam Deck; shadows close to the camera get a little softer. Off is as shipped."), d.shadow_lite, 0);
        static const char* const stagger_labels[] = {TR("Every frame (default)"), TR("Staggered (faster)")};
        static const int stagger_values[] = {0, 1};
        ChoiceRow(TR("Shadow timing"), s.shadow_stagger, stagger_labels, stagger_values, 2,
                  TR("Redraws the far shadow maps less often: the nearest every frame, the next every 2nd frame, the far ones every 3rd. A few FPS more on the Steam Deck; far shadows can trail moving objects by a frame. Every frame is as shipped."), d.shadow_stagger, 0);
        SliderRow(TR("Haze color fringe"), s.haze_fringe, 0, 100, "%d%%",
                  TR("The game's chromatic aberration on the light haze: yellow and blue edges around objects against fog, strongest toward the screen edges. Sharp anti-aliasing (DLAA, DLSS) makes it stand out more. Default 0% gives clean edges; 100% is as shipped."), d.haze_fringe, 100);
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Textures"));
    if (BeginRows("##textures")) {
        // native_vkb_aa.cpp LookFor: the bias while DLAA or FSR native AA runs, the anisotropy rule on every
        // sampler. Greyed where TLG_VKB_PICTURE_SETTINGS lacks the part (b is off by default: hair and fur sparkle).
        ImGui::BeginDisabled(!Core::Vkb::Aa::PicturePart('b'));
        Row(TR("Texture LOD bias (DLAA)"));
        int bias = s.lod_bias;
        char bias_text[32];
        std::snprintf(bias_text, sizeof(bias_text), "%+.2f", bias * 0.25f);
        // PS4: the game's own bias (0).
        const Marks bias_marks{Format("%+.2f", d.lod_bias * 0.25f), Format("%+.2f", 0.0f)};
        ImGui::SetNextItemWidth(-ResetWidth(true));
        if (StepSliderInt("##value", &bias, -12, 4, bias_text, ImGuiSliderFlags_AlwaysClamp)) {
            Store(s.lod_bias, std::clamp(bias, -12, 4), true);
        }
        Help(TR("Sharper (below 0) or softer (above 0) scene textures under DLAA; no effect without DLAA. -1.00 is NVIDIA's advice for native resolution. Lower brings out fine detail, mostly on grass (-3.00 has 31% more fine detail than +1.00), but can shimmer in motion."), bias_marks);
        ResetButtons(s.lod_bias, d.lod_bias.load(), std::optional<int>(0), bias_marks);
        ImGui::PopID();
        ImGui::EndDisabled();
        static const char* const aniso_labels[] = {TR("Game"), "2x", "4x", "8x", "16x"};
        static const int aniso_values[] = {0, 2, 4, 8, 16};
        ImGui::BeginDisabled(!Core::Vkb::Aa::PicturePart('a'));
        ChoiceRow(TR("Anisotropic filtering"), s.aniso, aniso_labels, aniso_values, 5,
                  TR("Keeps ground and wall textures sharp at shallow angles. The game uses trilinear and 4x. In our tests (a stone path, a pillar hall) 16x looked the same as Game; it stays on because the cost is very small."), d.aniso, 0);
        ImGui::EndDisabled();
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
        // native_vkb_texture_pack.cpp; greyed with TLG_VKB_TEXTURE_PACK=0
        static const bool packs_on = Core::Diag::On("TLG_VKB_TEXTURE_PACK", true);
        ImGui::BeginDisabled(!packs_on);
        ChoiceRow(TR("Texture pack"), s.texture_pack, pack_labels.data(), pack_values.data(),
                  int(pack_labels.size()),
                  TR("AI-upscaled versions of the game's textures, made from your own copy of the game (ps4-texturepack-generator, docs/texture-pack.md); the game files are not changed. Switches live; textures appear as they load (a second or two)."), d.texture_pack, 0);
        ImGui::EndDisabled();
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
        int render_w = 0, render_h = 0;
        TlgSettings::StartupRenderSize(render_w, render_h);
        std::snprintf(text, sizeof(text), "%d x %d", render_w, render_h);
        InfoRow(TR("Game image"), text);
        std::snprintf(text, sizeof(text), "%d x %d", int(ImGui::GetIO().DisplaySize.x), int(ImGui::GetIO().DisplaySize.y));
        InfoRow(TR("Windowed"), text);
        InfoRow(TR("Sharpening"), !s.sharpen || !Core::Vkb::PostFx::CasSwitch() ? TR("off") : s.rcas_applied ? TR("applied (CAS)") : TlgSettings::AaSharpenedRecently() ? TR("applied (RCAS, in the AA step)") : TR("not applied"));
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
        ImGui::TextDisabled("%s", Core::Diag::Raw("TLG_LAB") ? TR("No rows in the TLG_LAB file.")
                                                         : TR("Set TLG_LAB to a file with the rows to show them here."));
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
            if (StepSliderFloat("##value", &v, row.lo, row.hi, row.format.c_str())) {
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

void PerformanceTab() {
    namespace G = TlgGraphics;
    auto& s = TlgSettings::Get();
    const auto& d = Defaults();
    // tlg: no render-resolution or engine-frame-rate patches here (TLG has its own).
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
        static const char* const slow_labels[] = {TR("Keep the slow motion (advised)"),
                                                  TR("Skip the slow motion")};
        static const int slow_values[] = {0, 1};
        ChoiceRow(TR("Slow-motion freeze fix (60 FPS / unlocked)"),
                  s.slow_motion, slow_labels, slow_values, 2,
                  TR("Two moments play in slow motion: the jump to Trico's tail (s06_FallingBridge) and the "
                     "collapsing bridge (s10_Pit). Applies when the scene starts."),
                  d.slow_motion);
        // The shader store on disk, its pre-build from the shader list and the import of recorded shader
        // recipes (arico/vk/native_vkb_shader_prebuild.h).
        CheckRow(TR("Build shaders ahead"), s.shader_prebuild,
                 TR("At start, builds the shaders of the shader list that comes with the port in the background, so "
                    "places you see for the first time stutter less. The first start after an update or after "
                    "clearing the shader cache takes longer: loading a stage waits until the build is done. The list "
                    "holds only build recipes, no game code. Applies at the next start. On by default."),
                 d.shader_prebuild);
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
        // in TlgPerfStats::ItemOrder
        static const char* const names[] = {"FPS", TR("1% low (slowest frames, last 10 s)"), TR("Frametime"), "Upscaler", TR("GPU (name and use)"),
                                            TR("CPU (game)"), TR("RAM (game / total)"), TR("VRAM (used / available)")};
        for (unsigned item = 0; item < std::size(TlgPerfStats::ItemOrder); ++item) {
            const unsigned bit = TlgPerfStats::ItemOrder[item];
            bool on = (s.overlay_items & bit) != 0;
            if (StepCheckbox(names[item], &on)) {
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
        char text[160];
        InfoRow(TR("Game"), Base::game_serial.c_str());
        if (const u32 total = build_total) {
            std::snprintf(text, sizeof(text), TR("Building shaders %u%%"), u32(u64(std::min(build_done.load(), total)) * 100 / total));
        } else {
            std::snprintf(text, sizeof(text), "%s", TR("ready"));
        }
        InfoRow(TR("Shader cache"), text);
        ImGui::EndTable();
    }
}

// Sound output (src/runtime_audio.c, tlg.ini audio_mute / audio_device / audio_surround). Mute is
// live; the game opens its audio at boot, so the other two apply at the next start. The device
// list is SDL's (the runtime's own).
void SoundRows() {
    auto& s = TlgSettings::Get();
    ImGui::SeparatorText(TR("Sound"));
    if (!BeginRows("##sound")) {
        return;
    }
    CheckRow(TR("Mute game sound"), s.audio_mute,
             TR("Silences the game, including the trophy sound. Works at once; other programs keep their sound."),
             false);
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
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::SeparatorText(TR("Controller"));
    if (BeginRows("##padicons")) {
        static const char* const icon_labels[] = {TR("Automatic"), "PlayStation", "Xbox", TR("Keyboard and mouse")};
        static const int icon_values[] = {0, 1, 2, 3};
        ChoiceRow(TR("Button icons"), s.button_icons, icon_labels, icon_values, 4,
                  TR("The buttons drawn in the game's hints. Automatic follows what was used last: a controller, or the keyboard and mouse."),
                  0);
        CheckRow(TR("Hide button hints"), s.hide_hints,
                 TR("The game's button hint boxes are never shown. The tutorial still runs in the background, so nothing is skipped."),
                 false);
        CheckRow(TR("Rumble"), s.rumble, TR("The controller vibrates when the game asks for it."), d.rumble);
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
        const char* env = Core::Diag::Raw("TLG_KEY_MAP");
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

// tlg: Extras tab: jump to any start point of the story (as the game's QA menu does, without
// turning it on) and extra Tricos. Commands run at the game's next settings tick.
// The move bar: all moves of TlgFun::Actions as icons (TlgFunIcons, same order) with the name under
// each and as a tooltip, one group at a time behind coloured group buttons (user 2026-11-15).
// Favourites come first: right-click a move to star it (at most 16, tlg.ini trico_favourites).
// Extras tab and F12.
void MakeMoveIcons() {
    static bool tried = false;
    if (tried) {
        return;
    }
    tried = true;
    TlgPng::Image atlas;
    if (!TlgPng::DecodeRgba(TlgFunIcons::Png, sizeof(TlgFunIcons::Png), atlas) || atlas.rgba.empty()) {
        std::printf("Fun: move icons did not decode\n");
        return;
    }
    move_icons = IM_NEW(ImTextureData)();
    move_icons->Create(ImTextureFormat_RGBA32, atlas.width, atlas.height);
    std::memcpy(move_icons->GetPixels(), atlas.rgba.data(), atlas.rgba.size());
    ImGui::RegisterUserTexture(move_icons);
}

struct MoveGroup {
    const char* name;
    std::vector<int> moves; // indexes into TlgFun::Actions
    ImVec4 color;
};

constexpr int MaxFavourites = 16;

// The icon of a move: its place among the moves (headers do not count).
int MoveIcon(int action) {
    int icon = 0;
    for (int i = 0; i < action; ++i) {
        icon += TlgFun::Actions[i].command ? 1 : 0;
    }
    return icon;
}

// The groups in TlgFun::Actions order, coloured like their icons (tools/fun-icons/make_icons.py GROUPS).
const std::vector<MoveGroup>& MoveGroups() {
    static std::vector<MoveGroup> groups;
    if (!groups.empty()) {
        return groups;
    }
    const ImVec4 colors[] = {
        ImVec4(214 / 255.f, 120 / 255.f, 230 / 255.f, 1), // Sealed and unique features
        ImVec4(222 / 255.f, 168 / 255.f, 72 / 255.f, 1), // Sounds and moods
        ImVec4(70 / 255.f, 190 / 255.f, 180 / 255.f, 1), // Body
        ImVec4(235 / 255.f, 120 / 255.f, 110 / 255.f, 1), // Play
        ImVec4(150 / 255.f, 200 / 255.f, 80 / 255.f, 1), // Tummy
        ImVec4(120 / 255.f, 130 / 255.f, 235 / 255.f, 1), // Rest
        ImVec4(150 / 255.f, 150 / 255.f, 160 / 255.f, 1), // May not work
    };
    for (int i = 0; i < int(std::size(TlgFun::Actions)); ++i) {
        const auto& a = TlgFun::Actions[i];
        if (!a.command) {
            const ImVec4 color = groups.size() < std::size(colors) ? colors[groups.size()] : colors[std::size(colors) - 1];
            groups.push_back({a.name, {}, color});
        } else if (!groups.empty()) {
            groups.back().moves.push_back(i);
        }
    }
    return groups;
}

// The favourites (indexes into TlgFun::Actions) from tlg.ini trico_favourites, in the saved order.
std::vector<int>& Favourites() {
    static std::vector<int> list;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::istringstream stream{TlgSettings::Get().trico_favourites};
        std::string name;
        while (std::getline(stream, name, ',') && int(list.size()) < MaxFavourites) {
            for (int i = 0; i < int(std::size(TlgFun::Actions)); ++i) {
                const char* command = TlgFun::Actions[i].command;
                if (command && name == command && std::find(list.begin(), list.end(), i) == list.end()) {
                    list.push_back(i);
                }
            }
        }
    }
    return list;
}

void ToggleFavourite(int action) {
    auto& list = Favourites();
    const auto found = std::find(list.begin(), list.end(), action);
    if (found != list.end()) {
        list.erase(found);
    } else if (int(list.size()) < MaxFavourites) {
        list.push_back(action);
    } else {
        return;
    }
    std::string text;
    for (const int i : list) {
        text += (text.empty() ? "" : ",") + std::string(TlgFun::Actions[i].command);
    }
    TlgSettings::Get().trico_favourites = text;
    TlgSettings::Save();
}

// A small gold star in the top right corner of the last item.
void DrawFavouriteStar() {
    const ImVec2 corner = ImGui::GetItemRectMax();
    const float r = ImGui::GetItemRectSize().x * 0.13f;
    const ImVec2 c(corner.x - r * 1.1f, ImGui::GetItemRectMin().y + r * 1.1f);
    ImVec2 points[10];
    for (int i = 0; i < 10; ++i) {
        const float angle = -IM_PI / 2 + float(i) * IM_PI / 5;
        const float len = i % 2 ? r * 0.45f : r;
        points[i] = ImVec2(c.x + std::cos(angle) * len, c.y + std::sin(angle) * len);
    }
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (int i = 0; i < 10; i += 2) {
        draw->AddTriangleFilled(points[(i + 9) % 10], points[i], points[i + 1], IM_COL32(255, 210, 80, 255));
    }
    ImVec2 inner[5];
    for (int i = 0; i < 5; ++i) {
        inner[i] = points[i * 2 + 1];
    }
    draw->AddConvexPolyFilled(inner, 5, IM_COL32(255, 210, 80, 255));
    draw->AddPolyline(points, 10, IM_COL32(60, 35, 0, 220), ImDrawFlags_Closed, 1.0f);
}

void MoveButton(int action, float slot) {
    const auto& a = TlgFun::Actions[action];
    const int icon = MoveIcon(action);
    const float label_h = ImGui::GetTextLineHeight() * 0.8f * 3.0f; // "Roll on the ground" needs 3 lines
    ImGui::PushID(action);
    ImGui::BeginGroup();
    bool pressed;
    if (move_icons && icon < TlgFunIcons::Count) {
        const float u = float(TlgFunIcons::Size) / float(move_icons->Width);
        const float v = float(TlgFunIcons::Size) / float(move_icons->Height);
        const float x = float(icon % TlgFunIcons::Columns) * u, y = float(icon / TlgFunIcons::Columns) * v;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2, 2));
        pressed = ImGui::ImageButton("##move", move_icons->GetTexRef(), ImVec2(slot, slot), ImVec2(x, y),
                                     ImVec2(x + u, y + v));
        ImGui::PopStyleVar();
    } else {
        pressed = ImGui::Button("##move", ImVec2(slot + 4, slot + 4));
    }
    const bool hovered = ImGui::IsItemHovered();
    const auto& favourites = Favourites();
    const bool favourite = std::find(favourites.begin(), favourites.end(), action) != favourites.end();
    // Right mouse button, or Square / X on a controller in the menu.
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
        (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))) {
        ToggleFavourite(action);
    }
    if (favourite) {
        DrawFavouriteStar();
    }
    if (hovered) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f); // the sealed moves' story line wraps
        ImGui::TextUnformatted(a.name);
        for (int i = 0; a.help && i < int(std::size(TlgFun::SealedHelp)); ++i) {
            if (a.help == TlgFun::SealedHelp[i]) {
                ImGui::TextUnformatted(TR(TlgFun::SealedHelp[i]));
            }
        }
        for (int i = 0; a.help && i < int(std::size(TlgFun::UniqueHelp)); ++i) {
            if (a.help == TlgFun::UniqueHelp[i]) {
                ImGui::TextUnformatted(TR(TlgFun::UniqueHelp[i]));
            }
        }
        ImGui::TextUnformatted(favourite ? TR("Right-click: remove from favourites")
                               : int(favourites.size()) < MaxFavourites ? TR("Right-click: add to favourites")
                                                                        : TR("Favourites are full (16)"));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (pressed) {
        TlgFun::Act(a.command);
    }
    // The name under the icon, up to the bracket ("Roll on the ground (needs room)").
    const char* end = std::strstr(a.name, " (");
    const std::string label = end ? std::string(a.name, end) : std::string(a.name);
    ImGui::BeginChild("##label", ImVec2(slot + 4, label_h), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground |
                          ImGuiWindowFlags_NoNav);
    ImGui::SetWindowFontScale(0.8f);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(hovered ? ImVec4(1.0f, 0.86f, 0.5f, 1.0f) : ImVec4(0.92f, 0.92f, 0.92f, 1.0f), "%s",
                       label.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::EndGroup();
    ImGui::PopID();
}

// Group buttons (Favourites first, then the groups in their icon colours), then the moves of the
// picked group, per_row icons a row. The picked group is kept in tlg.ini trico_bar_group.
void MoveBar(float slot, int per_row) {
    const auto& groups = MoveGroups();
    auto& setting = TlgSettings::Get().trico_bar_group;
    const int current = std::clamp(setting.load(), 0, int(groups.size()));
    for (int g = 0; g <= int(groups.size()); ++g) {
        const bool picked = g == current;
        const ImVec4 color = g == 0 ? ImVec4(1.0f, 0.82f, 0.3f, 1.0f) : groups[g - 1].color;
        const auto shade = [&](float k, float alpha) { return ImVec4(color.x * k, color.y * k, color.z * k, alpha); };
        ImGui::PushStyleColor(ImGuiCol_Button, picked ? shade(0.85f, 1.0f) : shade(0.45f, 0.75f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, shade(1.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, shade(1.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, picked ? ImVec4(0.08f, 0.06f, 0.04f, 1.0f) : ImVec4(0.95f, 0.95f, 0.95f, 1.0f));
        if (g > 0) {
            ImGui::SameLine();
        }
        ImGui::PushID(g);
        if (ImGui::Button(g == 0 ? TR("Favourites") : groups[g - 1].name)) {
            setting = g;
            TlgSettings::Save();
        }
        ImGui::PopID();
        ImGui::PopStyleColor(4);
    }
    const std::vector<int> moves = current == 0 ? Favourites() : groups[current - 1].moves;
    if (moves.empty()) {
        ImGui::TextDisabled("%s", TR("No favourites yet. Right-click a move in another group to add it here."));
        return;
    }
    for (int i = 0; i < int(moves.size()); ++i) {
        if (i % per_row != 0) {
            ImGui::SameLine();
        }
        MoveButton(moves[i], slot);
    }
}

void MoveBarWindow() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y - 16.0f * base_scale),
                            ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##move_bar", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextDisabled("%s", TR("Trico's moves (F12 hides). Right-click a move to add it to your favourites."));
    MoveBar(48.0f * base_scale, 12);
    ImGui::End();
}

// tlg: Trico Tricks, Trico's moves on their own tab (user 2026-11-05: moves out of the Extras tab).
void TricksTab() {
    // The move bar in the game (also F12), switched on from here (user 2026-12-06); it shows once
    // this menu is closed.
    bool bar = move_bar_open;
    if (StepCheckbox(TR("Move bar in the game (F12)"), &bar)) {
        move_bar_open = bar;
        ImGui::GetIO().MouseDrawCursor = menu_open || bar;
    }
    Help(TR("Shows Trico's moves as a bar at the bottom of the screen while you play, after this menu is closed. Click a move to ask Trico for it."));
    ImGui::TextDisabled("%s", TR("Click a move (also as a bar in the game: F12). Right-click a move to add it to your favourites."));
    MoveBar(44.0f * base_scale, 12);
    Help(TR("Asks the story's Trico to do it, as the game itself does. He first gets into the pose the move needs (stands up, sits or lies down). When the move does not start, he is reset to standing and asked once more, but never during a story event, a jump or a climb. His own mind can still win, and some moves need room (a roll can push the boy off a ledge). \"May not work\": not seen working in our tests."));
}

void FunTab() {
    static int stage = 0, point = 0;
    std::vector<const char*> stages;
    for (const auto& p : TlgFun::Points) {
        if (stages.empty() || std::strcmp(stages.back(), p.stage) != 0) {
            stages.push_back(p.stage);
        }
    }
    stage = std::clamp(stage, 0, int(stages.size()) - 1);
    std::vector<int> points;
    for (int i = 0; i < int(std::size(TlgFun::Points)); ++i) {
        if (std::strcmp(TlgFun::Points[i].stage, stages[stage]) == 0) {
            points.push_back(i);
        }
    }
    point = std::clamp(point, 0, int(points.size()) - 1);
    ImGui::SeparatorText(TR("Jump to a place"));
    if (BeginRows("##jump")) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Stage"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##stage", stages[stage])) {
            for (int i = 0; i < int(stages.size()); ++i) {
                if (ImGui::Selectable(stages[i], i == stage)) {
                    stage = i;
                    point = 0;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Start point"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##point", TlgFun::Points[points[point]].area)) {
            for (int i = 0; i < int(points.size()); ++i) {
                if (ImGui::Selectable(TlgFun::Points[points[i]].area, i == point)) {
                    point = i;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button(TR("Jump there"))) {
        const auto& p = TlgFun::Points[points[point]];
        TlgFun::Jump(p.stage, p.area);
        SetOpen(false);
    }
    Help(TR("Starts the stage at this point, as the game's own level select does. The story continues from there, and the game can save there at its next checkpoint: keep a copy of your save (launcher: Saves folder) if you want to go back."));

    ImGui::SeparatorText(TR("Extra Tricos"));
    // The count comes from the game; ask again every 2 seconds while this tab shows.
    static auto asked = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now - asked > std::chrono::seconds(2)) {
        asked = now;
        TlgFun::CountTricos();
    }
    const int tricos = TlgFun::Tricos();
    char text[64];
    std::snprintf(text, sizeof(text), "%s / %d", tricos < 0 ? "?" : std::to_string(tricos).c_str(), TlgFun::MaxTricos);
    if (BeginRows("##tricos")) {
        InfoRow(TR("Extra Tricos here"), text);
        ImGui::EndTable();
    }
    ImGui::BeginDisabled(tricos >= TlgFun::MaxTricos);
    if (ImGui::Button(TR("Add a Trico"))) {
        TlgFun::AddTrico();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add an enemy Trico")) {
        TlgFun::AddEnemyTrico();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(tricos == 0);
    if (ImGui::Button(TR("Remove extra Tricos"))) {
        TlgFun::RemoveTricos();
    }
    ImGui::EndDisabled();
    Help(TR("A new Trico appears next to the boy. At most 8 extra: with more, the game's physics runs out of room and the game crashes. For fun only: they do not follow the story and can block the way. A jump or another stage ends them."));
    Help("An enemy Trico is the armoured one from later in the story. It appears a bit further away from the boy. It counts to the same limit of 8.");

    ImGui::SeparatorText("Trico's size");
    float size = TlgFun::SizeNow();
    ImGui::SetNextItemWidth(260);
    if (StepSliderFloat("##size", &size, TlgFun::SizeMin, TlgFun::SizeMax, "%.2fx")) {
        TlgFun::Size(size);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(size == 1.0f);
    if (ImGui::Button("Normal size")) {
        TlgFun::Size(1.0f);
    }
    ImGui::EndDisabled();
    Help("Makes the story's Trico bigger or smaller, the whole of him. A big Trico may not fit through narrow spots, so make him normal again to pass. A jump or a new stage brings back his normal size.");

    ImGui::SeparatorText("Free camera");
    bool free_cam = TlgFun::FreeCameraOn();
    ImGui::BeginDisabled(TlgFun::PhotoModeOn());
    if (StepCheckbox("Free camera##freecam", &free_cam)) {
        TlgFun::FreeCamera(free_cam);
    }
    ImGui::EndDisabled();
    Help("The developers' own camera: it lets go of the normal camera that follows the boy. Turn it off to get the normal camera back. A jump or a new stage turns it off.");

    ImGui::SeparatorText(TR("Photo mode"));
    bool photo = TlgFun::PhotoModeOn();
    if (StepCheckbox(TR("Photo mode##photo"), &photo)) {
        TlgFun::PhotoMode(photo);
        if (photo) SetOpen(false);
    }
    Help(TR("The world stands still and you fly the camera to take a picture. Left stick: fly. Right stick: look around. The other buttons are set on the Controls tab and shown on screen in photo mode. Print Screen also saves a screenshot to user/screenshots. F9 (or this menu) turns it on and off. A jump turns it off."));
    bool photo_hdr = TlgSettings::Get().photo_hdr;
    Store(TlgSettings::Get().photo_hdr, photo_hdr,
          StepCheckbox(TR("Also save an HDR picture##photohdr"), &photo_hdr));
    Help(TR("With HDR on, every photo is saved twice: a normal picture that looks right everywhere, and an HDR picture (name ending in -hdr.png) for HDR screens; Chrome and Edge show it in HDR. Off: only the normal picture. With HDR off there is only the normal picture."));

    ImGui::SeparatorText("Tricopilot");
    const bool pilot = TlgFun::TricopilotOn();
    ImGui::BeginDisabled(pilot);
    if (ImGui::Button(TR("Start Tricopilot"))) {
        TlgFun::Tricopilot(true);
        SetOpen(false);
    }
    Help(TR(TlgFun::TricopilotHelp));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!pilot);
    if (ImGui::Button(TR("Stop Tricopilot"))) {
        TlgFun::Tricopilot(false);
    }
    Help(TR("Gives Trico and the camera back to you. He stops where he stands, and the normal camera follows the boy again."));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%s", pilot ? TR("driving") : TR("off"));

    int cam = int(TlgFun::TricopilotCamera());
    const char* cam_names[] = {TR(TlgFun::PilotCamNames[0]),
                               TR(TlgFun::PilotCamNames[1]),
                               TR(TlgFun::PilotCamNames[2]),
                               TR(TlgFun::PilotCamNames[3])};
    ImGui::SetNextItemWidth(180.0f);
    if (StepCombo(TR("Camera##pilotcam"), &cam, cam_names, 4)) {
        TlgFun::TricopilotCamera(TlgFun::PilotCam(cam));
    }
    Help(TR(TlgFun::TricopilotCamHelp));

    ImGui::SeparatorText(TR("Trico's eyes"));
    bool disco = TlgFun::DiscoOn();
    if (StepCheckbox(TR("Disco eyes"), &disco)) {
        TlgFun::Disco(disco);
    }
    static float colour[3] = {1.0f, 0.08f, 0.08f};
    if (ImGui::ColorEdit3(TR("Eye colour"), colour, ImGuiColorEditFlags_NoInputs)) {
        TlgFun::EyeColour(int(colour[0] * 255 + 0.5f), int(colour[1] * 255 + 0.5f), int(colour[2] * 255 + 0.5f));
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!TlgFun::EyeCustom());
    if (ImGui::Button(TR("Normal colours"))) {
        TlgFun::EyeNormal();
    }
    ImGui::EndDisabled();
    Help(TR("Trico's eyes keep changing to random colours: the game's own hidden effect, normally only seen in a few story moments. Turning it off brings the normal colours back. A jump turns it off."));

    ImGui::SeparatorText("Trico's coat");
    if (BeginRows("##coat")) {
        SliderRow(TR("Trico fur and feather density"), TlgSettings::Get().trico_fur, 0, 500, "%d%%",
                  TR("How thick Trico's coat of fur and feathers is. Default 100% is as shipped (recommended); higher gives a fluffier Trico. Just for fun."), 100);
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Trico's drool");
    if (BeginRows("##drool")) {
        static const char* const drool_labels[] = {"Off (as released)", "Always", "As the developers planned"};
        static const int drool_values[] = {0, 1, 2};
        ChoiceRow("Drool", TlgSettings::Get().trico_drool, drool_labels, drool_values, 3, TlgFun::DroolHelp, 0);
        ImGui::EndTable();
    }

    // Trico's helmet (tlg_lua.cpp Helmet; also on the launcher's Extras page).
    ImGui::SeparatorText(TR("Trico's helmet"));
    if (BeginRows("##helmet")) {
        static const char* const helmet_labels[] = {TR("As in the story (default)"), TR("Armour helmet"),
                                                    TR("Broken helmet"), TR("The other Trico's mask"),
                                                    TR("No helmet")};
        static const int helmet_values[] = {0, 1, 2, 3, 4};
        ChoiceRow(TR("Helmet"), TlgSettings::Get().trico_helmet, helmet_labels, helmet_values, 5,
                  TR(TlgFun::HelmetHelp), 0);
        ImGui::EndTable();
    }

    // The boy's look (tlg_lua.cpp BoyLook; also on the launcher's Extras page).
    ImGui::SeparatorText(TR("Boy's look"));
    if (BeginRows("##boylook")) {
        static const char* look_labels[12];
        static const int look_values[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
        for (int i = 0; i < 12; ++i)
            look_labels[i] = TR(TlgFun::BoyLookNames[i]);
        ChoiceRow(TR("Look"), TlgSettings::Get().boy_look, look_labels, look_values, 12,
                  TR(TlgFun::BoyLookHelp), 0);
        static const char* tattoo_labels[5];
        static const int tattoo_values[] = {0, 1, 2, 3, 4};
        for (int i = 0; i < 5; ++i)
            tattoo_labels[i] = TR(TlgFun::TattooNames[i]);
        ChoiceRow(TR("Tattoos"), TlgSettings::Get().boy_tattoos, tattoo_labels, tattoo_values, 5,
                  TR(TlgFun::TattooHelp), 0);
        ImGui::EndTable();
    }

    // Mods (also on the launcher's Extras page; tlg_lua.cpp Treasures / Horns).
    ImGui::SeparatorText(TR("Mods"));
    if (BeginRows("##mods")) {
        CheckRow(TR("All treasures"), TlgSettings::Get().mod_treasures,
                 TR("Unlocks every treasure (outfits, Trico's feathers) and the Treasures entry in the options menu, "
                    "with the developers' own unlock. Stored in your save: turning it off does not take them back. "
                    "Your saves are backed up before the first unlock (the launcher's save manager can restore them). "
                    "Select them in the game's pause menu, under Items."),
                 false);
        // The horn models only exist after the launcher built them (Extras page); the game mounts
        // them at start (runtime_file.c), so check once: without them the checkmark does nothing.
        // models_version: the launcher's stamp next to the archive (tlg_run.py MODELS_VERSION):
        // 0 = nothing built, 1 = an old archive with the horns only, 2 = horns + foxtail toy.
        static const int models_version = [] {
            const char* ini = Core::Diag::Raw("TLG_CONFIG");
            std::string dir = ini && ini[0] ? ini : "tlg.ini";
            const size_t slash = dir.find_last_of("/\\");
            dir = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
            FILE* file = std::fopen((dir + "/mods-builtin/trico_other.psarc").c_str(), "rb");
            if (!file) return 0;
            std::fclose(file);
            int version = 1;
            if (FILE* stamp = std::fopen((dir + "/mods-builtin/trico_other.txt").c_str(), "rb")) {
                if (std::fscanf(stamp, "%d", &version) != 1) version = 1;
                std::fclose(stamp);
            }
            return version;
        }();
        const bool horns_built = models_version >= 1;
        const bool foxtail_built = models_version >= 2;
        ImGui::BeginDisabled(!horns_built);
        CheckRow(TR("ICO horns"), TlgSettings::Get().mod_horns,
                 TR("The boy wears horns, a nod to Ico. "
                    "Can be combined with the game's own Ico outfit (one of the treasures). "
                    "Turn it on in the launcher once first: the launcher builds the horn models on your PC."),
                 false);
        ImGui::EndDisabled();
        if (!horns_built) {
            Row("");
            ImGui::TextDisabled("%s", TR("Turn on ICO horns in the launcher (Extras page) once first."));
            ImGui::PopID();
        }
        ImGui::BeginDisabled(!foxtail_built);
        CheckRow(TR("Foxtail toy"), TlgSettings::Get().mod_foxtail,
                 TR("Unique to this port, recreated by us: the boy's foxtail toy, cut by the developers before release "
                    "(Trico's pounce for it stayed in the game). Foxtail grass is nekojarashi (猫じゃらし) in Japanese: "
                    "\"cat teaser\". Two Trico Tricks buttons use it: Foxtail (the boy holds it until you press it again) and "
                    "Foxtail play (he waves it and claps, Trico pounces). Our own model of a foxtail grass stalk. "
                    "Turn it on in the launcher once first: the launcher builds the model on your PC."),
                 false);
        ImGui::EndDisabled();
        if (!foxtail_built) {
            Row("");
            ImGui::TextDisabled("%s", TR("Turn on Foxtail toy in the launcher (Extras page) once first."));
            ImGui::PopID();
        }
        CheckRow(TR("Trico plays"), TlgSettings::Get().mod_plays,
                 TR("A Trico behaviour the developers built and then sealed \"for now\": now and then he sniffs the boy and paws at him. It only happens where his cheek rubs can happen too, with the boy clear of ledges."), true);
        static const char* const throw_labels[] = {TR("Off (as released)"), TR("As the developers designed")};
        static const int throw_values[] = {0, 1};
        ChoiceRow(TR("Trico throws up"), TlgSettings::Get().mod_throw_up, throw_labels, throw_values, 2,
                  TR("The developers sealed Trico throwing up \"by order\" in 2016. As the developers designed: when his stomach is full of barrels, he throws up the way they planned. The Throw up button in Trico Tricks works either way."), 0);
        CheckRow(TR("Cut narrator hints"), TlgSettings::Get().mod_hints,
                 TR("The 23 narrator hints the developers cut in September 2016. On: when you seem stuck, the narrator helps again, where they first placed his lines. They give puzzle solutions away."), true);
        static const char* const leaf_labels[] = {TR("Off"), TR("Low"), TR("Medium"), TR("High"), TR("Extreme")};
        static const int leaf_values[] = {0, 1, 2, 3, 4};
        ChoiceRow(TR("Realistic tree shade"), TlgSettings::Get().leaf_ao, leaf_labels, leaf_values, 5,
                  TR("Tree crowns look flat and too bright: the light inside them has no shadow between the layers of leaves. This darkens the light inside the crowns."), 0, 0);
        CheckRow(TR("Restored trophy"), TlgSettings::Get().mod_mischief,
                 TR("A trophy the developers cut before release, with their own rule: put three things on Trico while he sleeps or lies down, and let them stay there. "
                    "It shows in its own section of the Trophies tab and does not count toward the 24."),
                 false);
        static const char* const trust_labels[] = {TR("Off"), TR("Always"), TR("Only in the pause menu")};
        static const int trust_values[] = {0, 1, 2};
        ChoiceRow(TR("Trust meter"), TlgSettings::Get().trust_meter, trust_labels, trust_values, 3,
                  TR("Shows how much Trico trusts the boy, bottom left: always, or only while the game's pause menu is open. The game keeps this value and raises it chapter by chapter (1 to 16): the more he trusts the boy, the closer the boy can come when Trico is upset."),
                  0);
        ImGui::EndTable();
    }
}

int RestartChanges() {
    const auto& s = TlgSettings::Get();
    return TlgSettings::ResolutionPending() + (s.engine_fps != s.startup_engine_fps) +
           (s.hdr != s.startup_hdr) + (s.preset != s.startup_preset);
}

// tlg: Trophies tab and unlock pop-up (issue #60). Icons from the player's trophy file, made into
// textures on first use (present thread, imgui_mutex held). Names need the PS4 trophy key.
std::vector<std::pair<int, ImTextureData*>> trophy_icons;
TlgTrophy::Entry trophy_toast;
std::chrono::steady_clock::time_point trophy_toast_since{}, trophy_toast_until{};

ImTextureData* TrophyIcon(int id) {
    for (const auto& [icon_id, tex] : trophy_icons) {
        if (icon_id == id) {
            return tex;
        }
    }
    ImTextureData* tex = nullptr;
    const auto png = TlgTrophy::IconPng(id);
    TlgPng::Image image;
    if (!png.empty() && TlgPng::DecodeRgba(png.data(), png.size(), image) && !image.rgba.empty()) {
        tex = IM_NEW(ImTextureData)();
        tex->Create(ImTextureFormat_RGBA32, image.width, image.height);
        std::memcpy(tex->GetPixels(), image.rgba.data(), image.rgba.size());
        ImGui::RegisterUserTexture(tex);
    }
    trophy_icons.emplace_back(id, tex);
    return tex;
}

std::string TrophyName(const TlgTrophy::Entry& e) {
    if (e.id == TlgTrophy::Mischief) {
        return TR("Mischief");
    }
    if (!e.name.empty()) {
        return e.name;
    }
    char text[64];
    std::snprintf(text, sizeof(text), TR("Trophy %d"), e.id + 1);
    return text;
}

// The grade as a colour (no words, so nothing to translate): platinum, gold, silver, bronze.
ImVec4 TrophyGradeColor(char grade) {
    switch (grade) {
    case 'P': return ImVec4(0.78f, 0.84f, 0.95f, 1.0f);
    case 'G': return ImVec4(0.95f, 0.78f, 0.32f, 1.0f);
    case 'S': return ImVec4(0.80f, 0.80f, 0.82f, 1.0f);
    case 'B': return ImVec4(0.80f, 0.55f, 0.35f, 1.0f);
    case 'R': return ImVec4(0.70f, 0.58f, 0.92f, 1.0f); // restored (cut from the game)
    default: return ImVec4(0.85f, 0.72f, 0.45f, 1.0f);
    }
}

bool TrophyToastOn() {
    if (!TlgSettings::Get().trophy_popup) {
        // Switched off: no pop-up or chime; drop the waiting ones so they don't all show when it
        // is switched on again. The unlocks themselves are already saved.
        TlgTrophy::Entry skipped;
        while (TlgTrophy::TakeUnlockToast(skipped)) {
        }
        trophy_toast_until = {};
        return false;
    }
    return std::chrono::steady_clock::now() < trophy_toast_until || TlgTrophy::HasToast();
}

// Top left, like the console's: icon, "Trophy unlocked", the name, and the chime. 5 s each, one
// after another.
void TrophyToastBox() {
    const auto now = std::chrono::steady_clock::now();
    if (now >= trophy_toast_until) {
        if (!TlgTrophy::TakeUnlockToast(trophy_toast)) {
            return;
        }
        trophy_toast_since = now;
        trophy_toast_until = now + std::chrono::seconds(5);
        TlgTrophy::PlayChime();
    }
    const float in = std::chrono::duration<float>(now - trophy_toast_since).count();
    const float out = std::chrono::duration<float>(trophy_toast_until - now).count();
    const float alpha = std::clamp(std::min(in / 0.25f, out / 0.5f), 0.0f, 1.0f);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float k = viewport->WorkSize.y / 720.0f;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const std::string name = TrophyName(trophy_toast);
    const char* title = TR("Trophy unlocked");
    const float icon = 44 * k, pad = 10 * k, big = 15 * k, small = 13 * k;
    const float text_w = std::max(font->CalcTextSizeA(big, FLT_MAX, 0, name.c_str()).x,
                                  font->CalcTextSizeA(small, FLT_MAX, 0, title).x);
    // Top right, like the PS4; below the FPS counter / AA label when they sit in that corner.
    const float box_w = pad * 3 + icon + text_w;
    const float left = viewport->WorkPos.x + viewport->WorkSize.x - 28 * k - box_w;
    float top = viewport->WorkPos.y + 24 * k;
    for (const char* other : {"##fps", "##aa_label"}) {
        const ImGuiWindow* w = ImGui::FindWindowByName(other);
        if (w && (w->Active || w->WasActive) && w->Pos.y < viewport->WorkPos.y + viewport->WorkSize.y * 0.5f &&
            w->Pos.x + w->Size.x > left) {
            top = std::max(top, w->Pos.y + w->Size.y + 8 * k);
        }
    }
    const ImVec2 a(left, top);
    const ImVec2 b(a.x + box_w, a.y + pad * 2 + icon);
    auto col = [&](ImVec4 c, float x) { c.w *= alpha * x; return ImGui::GetColorU32(c); };
    draw->AddRectFilled(a, b, col(ImVec4(0.07f, 0.07f, 0.08f, 1), 0.92f), 12 * k);
    draw->AddRect(a, b, col(TrophyGradeColor(trophy_toast.grade), 0.9f), 12 * k, 0, 1.5f * k);
    const ImVec2 ia(a.x + pad, a.y + pad);
    if (ImTextureData* tex = TrophyIcon(trophy_toast.id)) {
        draw->AddImageRounded(tex->GetTexRef(), ia, ImVec2(ia.x + icon, ia.y + icon), ImVec2(0, 0), ImVec2(1, 1),
                              col(ImVec4(1, 1, 1, 1), 1.0f), 6 * k);
    }
    const float tx = ia.x + icon + pad;
    draw->AddText(font, small, ImVec2(tx, ia.y + 3 * k), col(TrophyGradeColor(trophy_toast.grade), 1.0f), title);
    draw->AddText(font, big, ImVec2(tx, ia.y + icon - big - 4 * k), col(ImVec4(0.94f, 0.92f, 0.87f, 1), 1.0f),
                  name.c_str());
}

// The key field (tlg.ini trophy_key). An empty field + "Use key" removes the key.
void TrophyKeyRows(int key_state) {
    auto& s = TlgSettings::Get();
    static char key_text[80] = {};
    static bool loaded = false;
    if (!loaded) {
        std::snprintf(key_text, sizeof(key_text), "%s", s.trophy_key.Get().c_str());
        loaded = true;
    }
    ImGui::SeparatorText(TR("Trophy key"));
    if (key_state == -1) {
        ImGui::TextColored(ImVec4(0.9f, 0.45f, 0.4f, 1), "%s", TR("This trophy key does not open the trophy file."));
    }
    ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x * 0.5f, 360.0f * base_scale));
    ImGui::InputText("##trophy_key", key_text, sizeof(key_text), ImGuiInputTextFlags_Password);
    Help(TR("Optional: the PS4 trophy key (32 hex digits) shows the trophy names. The port does not include it."));
    ImGui::SameLine();
    if (ImGui::Button(TR("Use key"))) {
        std::string text;
        for (const char* c = key_text; *c; ++c) {
            if (!std::isspace((unsigned char)*c)) text += *c;
        }
        s.trophy_key.Set(text);
        TlgSettings::Save();
        TlgTrophy::Reload();
    }
}

// One table of trophies (icon | dot, name, detail, unlock time).
void TrophyTable(const char* id, const std::vector<TlgTrophy::Entry>& list) {
    const float icon = 48.0f * base_scale;
    if (!list.empty() && ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("##icon", ImGuiTableColumnFlags_WidthFixed, icon);
        ImGui::TableSetupColumn("##text", ImGuiTableColumnFlags_WidthStretch);
        for (const auto& e : list) {
            const bool locked = e.unlocked_at == 0;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImTextureData* tex = TrophyIcon(e.id)) {
                ImGui::ImageWithBg(tex->GetTexRef(), ImVec2(icon, icon), ImVec2(0, 0), ImVec2(1, 1), ImVec4(0, 0, 0, 0),
                                   locked ? ImVec4(0.35f, 0.35f, 0.35f, 0.8f) : ImVec4(1, 1, 1, 1));
            } else {
                ImGui::Dummy(ImVec2(icon, icon));
            }
            ImGui::TableNextColumn();
            if (e.grade) {
                // A dot in the grade colour.
                const float size = ImGui::GetTextLineHeight();
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + size * 0.5f, at.y + size * 0.5f), size * 0.3f,
                                                            ImGui::GetColorU32(TrophyGradeColor(e.grade)));
                ImGui::Dummy(ImVec2(size, size));
                ImGui::SameLine();
            }
            const bool secret = locked && e.hidden;
            const std::string name = secret ? std::string(TR("Hidden trophy")) : TrophyName(e);
            if (locked) {
                ImGui::TextDisabled("%s", name.c_str());
            } else {
                ImGui::TextUnformatted(name.c_str());
            }
            const std::string detail = e.id == TlgTrophy::Mischief
                                           ? std::string(TR("Put three things on Trico while he sleeps, and let them stay there."))
                                           : e.detail;
            if (!detail.empty() && !secret) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("%s", detail.c_str());
                ImGui::PopTextWrapPos();
            }
            if (!locked) {
                char when[64] = "";
                const std::time_t t = std::time_t(e.unlocked_at);
                if (const std::tm* tm = std::localtime(&t)) std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", tm);
                ImGui::TextColored(ImVec4(0.55f, 0.8f, 0.5f, 1), "%s", when);
            }
        }
        ImGui::EndTable();
    }
}

// One setting of ray tracing (ray_settings.h): a check box or a slider with its Default button
bool RayRow(const RaySettings::Row& row, RaySettings::Values& values) {
    RaySettings::Values defaults;
    float& value = row.In(values);
    const float def = row.In(defaults);
    bool changed = false;
    ImGui::PushID(row.key.c_str());
    Row(TR(row.label.c_str()));
    if (row.format == nullptr) {
        bool on = value != 0;
        if (StepCheckbox("##value", &on)) {
            value = on ? 1.0f : 0.0f;
            changed = true;
        }
        Help(TR(row.help.c_str()), {OnOff(def != 0), ""});
    } else {
        const Marks marks{Format(row.format, def), ""};
        ImGui::SetNextItemWidth(-ResetWidth(false));
        changed = StepSliderFloat("##value", &value, row.low, row.high, row.format, ImGuiSliderFlags_AlwaysClamp);
        Help(TR(row.help.c_str()), marks);
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("Default"))) {
            value = def;
            changed = true;
        }
        Help(TR("Back to the default."), marks);
    }
    ImGui::PopID();
    ImGui::PopID();
    return changed;
}

// The lights ray tracing used in the last picture, nearest first
void RayLightsHere() {
    const bool open = ImGui::CollapsingHeader(TR("Lights here"));
    Help(TR("Every light the ray tracing used in the last picture, nearest first. Turn on \"Show the lights\" to see where they are."));
    if (!open) {
        return;
    }
    const auto lights = Core::Vk::RayRecorder::SeenLamps();
    if (lights.empty()) {
        ImGui::TextDisabled("%s", TR("No ray traced lights in the last picture."));
        return;
    }
    static const char* const names[RaySettings::KindCount] = {TR("Torches and flames"), TR("Glowing barrels"), TR("Trico's eyes"), TR("Light shafts"),
                                                              TR("Bounce light"), TR("Made-up bounce light"), TR("Other spot lamps")};
    if (!ImGui::BeginTable("##lights", 4, ImGuiTableFlags_SizingStretchProp)) {
        return;
    }
    ImGui::TableSetupColumn(TR("Light"), ImGuiTableColumnFlags_WidthStretch, 0.46f);
    ImGui::TableSetupColumn(TR("Distance"), ImGuiTableColumnFlags_WidthStretch, 0.18f);
    ImGui::TableSetupColumn(TR("Reach"), ImGuiTableColumnFlags_WidthStretch, 0.18f);
    ImGui::TableSetupColumn(TR("Shadows"), ImGuiTableColumnFlags_WidthStretch, 0.18f);
    ImGui::TableHeadersRow();
    int id = 0;
    for (const auto& light : lights) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const float top = std::max({light.colour[0], light.colour[1], light.colour[2], 0.001f});
        ImGui::PushID(id++);
        ImGui::ColorButton("##colour", ImVec4(light.colour[0] / top, light.colour[1] / top, light.colour[2] / top, 1),
                           ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop,
                           ImVec2(ImGui::GetTextLineHeight(), ImGui::GetTextLineHeight()));
        ImGui::PopID();
        ImGui::SameLine();
        ImGui::TextUnformatted(names[light.kind]);
        ImGui::TableNextColumn();
        ImGui::Text("%.1f m", light.distance);
        ImGui::TableNextColumn();
        ImGui::Text("%.1f m", light.reach);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(light.shadow ? TR("yes") : TR("no"));
    }
    ImGui::EndTable();
}

void RayTab() {
    auto& s = TlgSettings::Get();
    if (!Core::Vk::RayDevice::On()) {
        ImGui::TextColored(MenuWarn, "%s", TR("This graphics card or its driver has no ray tracing."));
        return;
    }
    if (BeginRows("##ray_on")) {
        Row(TR("Ray tracing"));
        bool on = s.ray_tracing != 0;
        const bool changed = StepCheckbox("##value", &on);
        Store(s.ray_tracing, on ? 1 : 0, changed);
        Help(TR("Real shadows for the lamps and the sun, corner shading and bounced light, traced on the graphics card. It costs FPS. Off is as shipped."),
             {OnOff(Defaults().ray_tracing != 0), ""});
        ImGui::PopID();
        ImGui::EndTable();
    }
    RaySettings::Values values = RaySettings::Now();
    bool changed = false;
    if (BeginRows("##ray_sets")) {
        Row(TR("Saved sets"));
        for (const char slot : {'A', 'B', 'C'}) {
            const char name[] = {slot, 0};
            ImGui::PushID(name);
            if (slot != 'A') ImGui::SameLine();
            ImGui::BeginDisabled(!RaySettings::SetExists(slot));
            if (ImGui::Button(name) && RaySettings::LoadSet(slot)) values = RaySettings::Now();
            Help(TR("Loads the settings kept under this letter."));
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("save"))) RaySettings::SaveSet(slot);
            Help(TR("Keeps the settings of this tab under this letter."));
            ImGui::PopID();
        }
        ImGui::PopID();
        ImGui::EndTable();
    }
    RayLightsHere();
    const auto rows = RaySettings::Rows();
    for (size_t at = 0; at < rows.size();) {
        const std::string& group = rows[at].group;
        const size_t first = at;
        while (at < rows.size() && rows[at].group == group) ++at;
        if (!ImGui::CollapsingHeader(TR(group.c_str()), first == 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0)) continue;
        if (BeginRows(group.c_str())) {
            for (size_t i = first; i < at; ++i) changed |= RayRow(rows[i], values);
            ImGui::EndTable();
        }
    }
    if (ImGui::Button(TR("Reset all"))) {
        values = RaySettings::Values{};
        changed = true;
    }
    Help(TR("Back to the default values."));
    if (changed) {
        RaySettings::Set(values);
        ray_dirty = true;
    }
    if (ray_dirty && !ImGui::IsAnyItemActive()) {
        ray_dirty = false;
        RaySettings::Save();
    }
}

void TrophiesTab() {
    int key_state = 0;
    std::string title;
    const auto list = TlgTrophy::List(&key_state, &title);
    if (!list.empty()) {
        int done = 0;
        for (const auto& e : list) done += e.unlocked_at != 0;
        ImGui::Text(TR("%d of %d trophies unlocked"), done, int(list.size()));
        ImGui::ProgressBar(float(done) / float(list.size()), ImVec2(-1, 0), "");
    }
    TrophyTable("##trophies", list);
    // The restored trophies: shown while their switch is on, or once unlocked. Not in the count above.
    auto extras = TlgTrophy::ListExtra();
    std::erase_if(extras, [](const TlgTrophy::Entry& e) {
        return e.id == TlgTrophy::Mischief && !TlgSettings::Get().mod_mischief && !e.unlocked_at;
    });
    if (!extras.empty()) {
        ImGui::SeparatorText(TR("Restored (cut from the game)"));
        TrophyTable("##trophies_restored", extras);
    }
    if (BeginRows("##trophy_rows")) {
        CheckRow(TR("Pop-up and sound on unlock"), TlgSettings::Get().trophy_popup,
                 TR("Off: no pop-up or sound while you play. Unlocks are still saved and listed here."), true);
        ImGui::EndTable();
    }
    ImGui::TextColored(ImVec4(0.9f, 0.45f, 0.4f, 1), "%s",
                       TR("Trophy names need the trophy key. Without it the pop-up only shows a number."));
    TrophyKeyRows(key_state);
}

void Menu() {
    auto& s = TlgSettings::Get();
    const float k = base_scale;
    const ImGuiIO& io = ImGui::GetIO();
    // Circle (Cross when swapped) or Esc goes back: closes a list or stops an edit first (ImGui does
    // that), and closes the menu only when nothing was open on the previous frame either.
    static bool busy_before = false;
    const ImGuiKey cancel = io.ConfigNavSwapGamepadButtons ? ImGuiKey_GamepadFaceDown : ImGuiKey_GamepadFaceRight;
    const bool busy = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) || ImGui::IsAnyItemActive() ||
                      capture_slot >= 0 || quit_key_capture || io.WantTextInput;
    bool keep_open = !(ImGui::IsKeyPressed(cancel, false) && !busy && !busy_before);

    // A side panel over the live game, like the game's own menus: dark on the left, fading out
    // to the right, so the picture stays visible for comparisons.
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float width = std::min(std::max(viewport->WorkSize.x * 0.40f, 600.0f * k), viewport->WorkSize.x);
    const ImVec2 at = viewport->WorkPos;
    {
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        const float y1 = at.y + viewport->WorkSize.y, edge = at.x + width, fade = 90.0f * k;
        const ImU32 dark = IM_COL32(4, 5, 7, 215), mid = IM_COL32(4, 5, 7, 170), clear = IM_COL32(4, 5, 7, 0);
        dl->AddRectFilledMultiColor(at, ImVec2(edge, y1), dark, mid, mid, dark);
        dl->AddRectFilledMultiColor(ImVec2(edge, at.y), ImVec2(edge + fade, y1), mid, clear, clear, mid);
    }
    ImGui::SetNextWindowPos(at, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, viewport->WorkSize.y), ImGuiCond_Always);
    const int style_pushed = PushMenuStyle(k);
    if (!ImGui::Begin("##pc_settings", nullptr,
                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBackground |
                          ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::End();
        PopMenuStyle(style_pushed);
        return;
    }
    glow_next_bottom = -1.0f;
    glow_next_focused = false;

    // Header: "PC Settings", then the game's own title (param.sfo) and this port's name.
    static const std::string heading = [] {
        const std::string_view title = Base::game_title;
        return std::string(!title.empty() ? title : "The Last Guardian") + "  -  The Definitive Edition";
    }();
    ImGui::PushFont(nullptr, 30.0f);
    ImGui::TextUnformatted(TR("PC Settings"));
    ImGui::PopFont();
    ImGui::TextDisabled("%s", heading.c_str());
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImGui::GetWindowDrawList()->AddRectFilledMultiColor(ImVec2(p.x, p.y + 4.0f * k), ImVec2(p.x + w, p.y + 4.0f * k + 1.0f),
                                                           IM_COL32(255, 246, 225, 110), IM_COL32(255, 246, 225, 0),
                                                           IM_COL32(255, 246, 225, 0), IM_COL32(255, 246, 225, 110));
        ImGui::Dummy(ImVec2(w, 14.0f * k));
    }

    footer_help = nullptr;
    constexpr int TabCount = 8; // tlg: Lab tab out of the menu (user 2026-11-05); Trophies (issue #60)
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
                                                   "Trico Tricks", TR("Trophies"), TR("Ray tracing")};
        for (int tab = 0; tab < TabCount; ++tab) {
            const ImGuiTabItemFlags flags = requested_tab == tab ? ImGuiTabItemFlags_SetSelected : 0;
            // The tabs are out of the d-pad's reach: L1 / R1 or a click switch them (user 2026-12-06).
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            const bool open = ImGui::BeginTabItem(tabs[tab], nullptr, flags);
            ImGui::PopItemFlag();
            if (!open) {
                continue;
            }
            if (s.menu_tab != tab && requested_tab < 0) {
                s.menu_tab = tab;
                dirty = true;
            }
            // Flattened: the controller moves from the tabs straight onto the rows, not onto the
            // body as one block (user 2026-12-06).
            if (ImGui::BeginChild("##body", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened)) {
                MenuGlow(k);
                switch (tab) {
                case 1: ImageTab(); break;
                case 2: PerformanceTab(); break;
                case 3: ControlsTab(); break;
                case 4: FunTab(); break;
                case 5: TricksTab(); break;
                case 6: TrophiesTab(); break;
                case 7: RayTab(); break;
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
        ImGui::TextColored(MenuWarn, "%d change%s need%s a restart (unsaved progress is lost).",
                           changes, changes == 1 ? "" : "s", changes == 1 ? "s" : "");
        ImGui::SameLine();
        ImGui::BeginDisabled(!Core::Diag::Raw("TLG_RESTART_COMMAND"));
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
    if (ImGui::BeginChild("##help", ImVec2(0, help_height), ImGuiChildFlags_None, ImGuiWindowFlags_NoNav)) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", footer_help ? footer_help : TR("L1 / R1 or Q / E: switch tabs. Settings are saved in tlg.ini."));
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
    // Button hints on the left, Close on the right.
    const char* const back = io.ConfigNavSwapGamepadButtons ? "\xE2\x9C\x95" : "\xE2\x97\x8B"; // ✕ / ○
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("\xE2\x86\x91\xE2\x86\x93 %s     \xE2\x86\x90\xE2\x86\x92 %s     L1 R1 %s     %s / Esc %s",
                        TR("Choose"), TR("Change"), TR("Tab"), back, TR("Back"));
    const float close_width = ImGui::CalcTextSize(TR("Close")).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
                                  ImGui::GetWindowContentRegionMax().x - close_width));
    if (ImGui::Button(TR("Close"))) {
        keep_open = false;
    }
    ImGui::End();
    PopMenuStyle(style_pushed);
    glow_top = glow_next_top;
    glow_bottom = glow_next_bottom;
    busy_before = busy || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) || ImGui::IsAnyItemActive() ||
                  capture_slot >= 0 || quit_key_capture || io.WantTextInput;
    if (!keep_open) {
        SetOpen(false);
    }
}

// ---- The toast: drawing. The layout is in design pixels of a 1280x720 screen, times k. ----
constexpr u32 kToastText = 0xeef2f8, kToastPanel = 0x141923, kToastBorder = 0x2b3445, kToastOk = 0x4fd1a5;

ImU32 ToastColor(u32 rgb, float alpha = 1.0f) {
    return IM_COL32(rgb >> 16, (rgb >> 8) & 255, rgb & 255, int(std::clamp(alpha, 0.0f, 1.0f) * 255.0f));
}

struct ToastPainter {
    ImDrawList* dl;
    ImFont* font;
    float k;
    ImVec2 at; // the panel's top-left corner, in display pixels

    ImVec2 P(float x, float y) const { return ImVec2(at.x + x * k, at.y + y * k); }
    float Width(float size, const std::string& text) const {
        return font->CalcTextSizeA(size * k, FLT_MAX, 0.0f, text.c_str()).x / k;
    }
    // Text at (x, y) design pixels; bold is drawn twice, a hair apart (one embedded face).
    void Text(float x, float y, float size, u32 rgb, const std::string& text, bool bold = false,
              float alpha = 1.0f) const {
        const ImU32 col = ToastColor(rgb, alpha);
        dl->AddText(font, size * k, P(x, y), col, text.c_str());
        if (bold) dl->AddText(font, size * k, P(x + 0.55f, y), col, text.c_str());
    }
    void Box(float x0, float y0, float x1, float y1, u32 fill, float rounding, float alpha = 1.0f) const {
        dl->AddRectFilled(P(x0, y0), P(x1, y1), ToastColor(fill, alpha), rounding * k);
    }
    void Frame(float x0, float y0, float x1, float y1, u32 rgb, float rounding, float thickness,
               float alpha = 1.0f) const {
        dl->AddRect(P(x0, y0), P(x1, y1), ToastColor(rgb, alpha), rounding * k, 0, thickness * k);
    }
    void Line(float x0, float y0, float x1, float y1, u32 rgb, float thickness, float alpha = 1.0f) const {
        dl->AddLine(P(x0, y0), P(x1, y1), ToastColor(rgb, alpha), thickness * k);
    }
};

void ToastBox(ToastClock::time_point now) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    // 4-11: our dev tools (arico/diag/native_dev_keys.h)
    const char* text = toast_kind == 4 ? TR("Screenshot saved")
                       : toast_kind == 5 ? TR("Recording 5 seconds...")
                       : toast_kind == 6 ? TR("Video saved")
                       : toast_kind == 7 ? TR("Marker saved")
                       : toast_kind == 8 ? TR("Light marker saved")
                       : toast_kind == 9 ? TR("Debugger mode on (F6 marks, F5 freezes)")
                       : toast_kind == 10 ? TR("Frozen (F5 resumes)")
                                          : TR("Resumed");
    const float in = std::chrono::duration<float>(now - toast_since).count();
    const float out = std::chrono::duration<float>(toast_until - now).count();
    const float alpha = std::clamp(std::min(in / 0.15f, out / 0.4f), 0.0f, 1.0f);
    const float k = viewport->WorkSize.y / 720.0f;
    ToastPainter p{ImGui::GetForegroundDrawList(), ImGui::GetFont(), k, {}};
    const float w = 18 + 22 + 12 + p.Width(14.0f, text) + 20, h = 46;
    p.at = ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - (32 + w) * k,
                  viewport->WorkPos.y + viewport->WorkSize.y - (28 + h) * k);
    p.Box(0, 0, w, h, kToastPanel, 14.0f, 0.92f * alpha);
    p.Frame(0, 0, w, h, kToastBorder, 14.0f, 1.0f, alpha);
    p.Line(18, 24, 24, 30, kToastOk, 2.4f, alpha); // a check mark
    p.Line(24, 30, 36, 17, kToastOk, 2.4f, alpha);
    p.Text(52, 14, 14.0f, kToastText, text, true, alpha);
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
    if (const char* env = Core::Diag::Raw("TLG_PAD_MAP")) {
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
// Where the game's menu layer lands in the window: its rows, title and cursor (the layer the PC Settings
// row joins), in 1920x1080 layout units. The game spreads that layer's fixed 16:9 area over the frame; the
// launcher's resolution patch gives that area the frame's shape (tlg_patches.py, menu layer),
// so on a frame of another shape the layer keeps its proportions in the centred 16:9 box of the picture.
// Taller than 16:9 that holds with the game's own taller canvas (TLG_UI_CANVAS); without it
// (TLG_VKB_UI_CANVAS=0) the 1920x1080 interface is stretched over the whole picture. The picture, not the
// window: letterbox bars when the window has another shape than the render resolution (public issue 151;
// the presenter reports it with SetPicture).
struct InterfaceArea {
    float x, y, w, h;
};
InterfaceArea GameInterfaceArea() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const bool picture = picture_w > 0.0f && picture_h > 0.0f;
    InterfaceArea area{viewport->Pos.x + (picture ? picture_x : 0.0f), viewport->Pos.y + (picture ? picture_y : 0.0f),
                       picture ? picture_w : viewport->Size.x, picture ? picture_h : viewport->Size.y};
    // The patch is in when the launcher applied the size patch (wider) or the taller canvas (taller).
    static const bool wide_patch = [] {
        const char* size = Core::Diag::Raw("TLG_RESOLUTION_PATCH");
        int w = 0, h = 0;
        return size && std::sscanf(size, "%dx%d", &w, &h) == 2 && w * 9 > h * 16;
    }();
    static const bool tall_canvas = [] {
        const char* canvas = Core::Diag::Raw("TLG_UI_CANVAS");
        return canvas && *canvas;
    }();
    if (area.w * 9.0f > area.h * 16.0f + 1.0f && wide_patch) {
        const float w = area.h * 16.0f / 9.0f;
        area.x += (area.w - w) * 0.5f;
        area.w = w;
    } else if (area.w * 9.0f < area.h * 16.0f - 1.0f && tall_canvas) {
        const float h = area.w * 9.0f / 16.0f;
        area.y += (area.h - h) * 0.5f;
        area.h = h;
    }
    return area;
}

// The PC Settings row's text, at the game's own place of the row in its Options list (tlg_door_label,
// layout units), mapped like the rest of the game's interface (GameInterfaceArea). The letters keep
// their shape: their size follows the canvas's smaller scale, as the game's own letters do.
bool DoorLabelOn() {
    float x, y;
    int title;
    return !menu_open && tlg_door_label(&x, &y, &title);
}
void DoorLabel() {
    float x, y;
    int title;
    if (menu_open || !tlg_door_label(&x, &y, &title)) {
        return;
    }
    const InterfaceArea area = GameInterfaceArea();
    const float k = std::min(area.w / 1920.0f, area.h / 1080.0f);
    const float size = 30.0f * k;
    const char* text = TR("PC Settings");
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const ImVec2 at(area.x + x * area.w / 1920.0f, area.y + y * area.h / 1080.0f - size * 0.5f);
    // Like the game's rows: white letters with a dark rim and one soft drop shadow.
    ImFont* font = ImGui::GetFont();
    draw->AddText(font, size, ImVec2(at.x + 1.5f * k, at.y + 2.0f * k), IM_COL32(0, 0, 0, 140), text);
    // The rim: the text drawn dark in two rings of 16 steps around the letters (the game's rim is thick).
    for (const float r : {1.75f * k, 3.75f * k}) {
        for (int i = 0; i < 16; ++i) {
            const float a = float(i) * (6.2831853f / 16.0f);
            draw->AddText(font, size, ImVec2(at.x + r * std::cos(a), at.y + r * std::sin(a)), IM_COL32(12, 10, 8, 245), text);
        }
    }
    // The letters, a little heavier than the font's regular weight: drawn twice, the second time half a layout pixel to the right.
    draw->AddText(font, size, at, IM_COL32(245, 243, 236, 255), text);
    draw->AddText(font, size, ImVec2(at.x + 0.5f * k, at.y), IM_COL32(245, 243, 236, 255), text);
}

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

void ShaderBuildNote() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + pad,
                                   viewport->WorkPos.y + viewport->WorkSize.y - pad),
                            ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.35f);
    ImGui::Begin("##shader_build", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    if (const u32 total = build_total) {
        ImGui::TextDisabled(TR("Building shaders %u%%"), u32(u64(std::min(build_done.load(), total)) * 100 / total));
    }
    ImGui::End();
}

} // namespace

static bool InitImGui(const Device& device, vk::Format format, u32 image_count);

void Init(const Device& device, vk::Format format, u32 image_count) { // VKB
    InitImGui(device, format, image_count);
}

void SetColorFormat(vk::Format format) { // VKB: the presenter's swapchain changed its format (HDR on or off)
    std::scoped_lock lock{imgui_mutex};
    if (!initialized || overlay_color_format == static_cast<VkFormat>(format)) {
        return;
    }
    overlay_color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_PipelineInfo info{};
    info.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &overlay_color_format,
    };
    ImGui_ImplVulkan_CreateMainPipeline(&info);
    std::printf("Overlay: drawn for the %s screen format\n", vk::to_string(format).c_str());
}

void SetQueueMutex(std::mutex* mutex) { // VKB
    queue_mutex.store(mutex, std::memory_order_release);
}

void SetStatsDevice(TlgPerfStats::Device device) { // VKB
    std::scoped_lock lock{stats_device_mutex};
    stats_device = std::move(device);
}

static bool InitImGui(const Device& device, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return false;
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
    ApplyOverlayStyle(style);

    // The menu font: Liberation Sans, a little heavier than its regular weight (RasterizerMultiply darkens the letters'
    // soft edge pixels, at every size the overlay draws), then DejaVu Sans merged in for the signs Liberation Sans lacks.
    {
        ImFontConfig main_config;
        main_config.FontDataOwnedByAtlas = false;
        main_config.RasterizerMultiply = 1.25f;
        io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(tlg_menu_font_ttf),
                                       int(tlg_menu_font_ttf_end - tlg_menu_font_ttf), 18.0f, &main_config);
        ImFontConfig signs_config;
        signs_config.FontDataOwnedByAtlas = false;
        signs_config.MergeMode = true;
        io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(tlg_font_ttf), int(tlg_font_ttf_end - tlg_font_ttf),
                                       18.0f, &signs_config);
    }
    // A language pack in Japanese, Chinese, Korean, ...: neither built-in font has those characters, so a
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
        cjk_font_merged = merged;
        if (!merged && TlgLang::NeedsExtraFont()) {
            std::fprintf(stderr, "[tlg] language pack font: none found, set TLG_LANG_FONT=<font file>\n");
        }
    }

    const vk::Instance vk_instance = device.instance;
    ImGui_ImplVulkan_LoadFunctions(
        device.api_version,
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    overlay_color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = device.api_version;
    info.Instance = vk_instance;
    info.PhysicalDevice = device.physical_device;
    info.Device = device.device;
    info.QueueFamily = device.queue_family;
    info.Queue = device.queue;
    // Font atlas, menu icons and trophy pictures, with room to spare.
    info.DescriptorPoolSize = 128;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &overlay_color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return false;
    }
    initialized = true;
    std::printf("Overlay: menu ready (Insert or R3+L2)\n");
    return true;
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
        // Triggers: PadEvent. In the menu the left stick works as the d-pad (up/down: row,
        // left/right: value); the game gets a neutral pad meanwhile.
        const u8 axis = event.gaxis.axis;
        if (!is_open || (axis != SDL_GAMEPAD_AXIS_LEFTX && axis != SDL_GAMEPAD_AXIS_LEFTY)) {
            return false;
        }
        static int stick_dir[2] = {};
        static constexpr ImGuiKey stick_keys[2][2] = {{ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight},
                                                      {ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown}};
        const int a = axis == SDL_GAMEPAD_AXIS_LEFTX ? 0 : 1;
        const int value = event.gaxis.value;
        int dir = stick_dir[a];
        if (value > 16000) {
            dir = 1;
        } else if (value < -16000) {
            dir = -1;
        } else if (value > -8000 && value < 8000) {
            dir = 0; // back near the middle (the gap stops flicker at the edge)
        }
        if (dir != stick_dir[a]) {
            if (stick_dir[a]) io.AddKeyEvent(stick_keys[a][stick_dir[a] > 0], false);
            if (dir) io.AddKeyEvent(stick_keys[a][dir > 0], true);
            stick_dir[a] = dir;
        }
        return true;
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
// seconds of frames (tlg_run.py restores the previous ones otherwise).
void ConfirmRestart() {
    static u32 frames = 0;
    auto& s = TlgSettings::Get();
    if (!s.restart_unconfirmed || ++frames < 600) {
        return;
    }
    s.restart_unconfirmed = false;
    TlgSettings::Save();
    std::puts("Settings: graphics options confirmed after restart");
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
    // door_request: the PC Settings row was chosen; Render opens the menu, so it must run even
    // when nothing else is on screen (the game list is hidden already, #151).
    return initialized && (door_request || build_total || menu_open || now < toast_until || AaLabelOn() ||
                           NoticeActive() || quit_hold_start != 0 || pause_menu_open || DoorLabelOn() ||
                           s.show_fps || move_bar_open ||
                           TlgFun::PhotoModeOn() || TrophyToastOn() || TrustMeterOn());
}

void SetGameButtons(u32 buttons) {
    game_buttons = buttons;
}

bool CapturesInput() {
    return menu_open;
}

void SaveToast(int kind) {
    std::scoped_lock lock{imgui_mutex};
    const auto now = ToastClock::now();
    // Our dev tools (arico/diag/native_dev_keys: F12 / Shift+F12 capture, F6 / F7 markers, F5 / Shift+F5 frame walk): shown at once
    toast_kind = kind;
    toast_since = now;
    toast_until = now + std::chrono::milliseconds(kind == 5 ? 5000 : kind == 10 ? 8000 : 2600);
}

void SetPresentingGenerated(bool generated) {
    presenting_generated.store(generated, std::memory_order_relaxed);
}

void SetFrameGenerationName(const char* name) {
    fg_name.store(name != nullptr ? name : "", std::memory_order_relaxed);
}

void NoteBackendAa(const char* name) {
    backend_aa_at.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    backend_aa_name.store(name, std::memory_order_release);
}

void SetPicture(s32 x, s32 y, u32 width, u32 height) {
    picture_x = float(x);
    picture_y = float(y);
    picture_w = float(width);
    picture_h = float(height);
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) {
    // Present interval for the FPS readout (measured also while nothing is drawn).
    const auto now = std::chrono::steady_clock::now();
    const bool generated = presenting_generated.load(std::memory_order_relaxed);
    const float ms = std::chrono::duration<float, std::milli>(now - last_shown).count(); // any image on screen (ImGui's time step)
    last_shown = now;
    if (ms > 0.0f && ms < 1000.0f) {
        shown_ms_avg = shown_ms_avg == 0.0f ? ms : shown_ms_avg * 0.95f + ms * 0.05f;
    }
    if (generated) {
        last_generated = now;
    } else { // the FPS counter, frame time and 1% low: real frames only
        const float real_ms = std::chrono::duration<float, std::milli>(now - last_present).count();
        last_present = now;
        if (real_ms > 0.0f && real_ms < 1000.0f) {
            frame_ms_avg = frame_ms_avg == 0.0f ? real_ms : frame_ms_avg * 0.95f + real_ms * 0.05f;
            NoteFrameTime(now, real_ms);
        }
    }
    ConfirmRestart();
    QuitHoldTick();
    if (door_request.exchange(false)) {
        std::scoped_lock lock{imgui_mutex};
        SetOpen(true);
        door_opened = menu_open;
    }
    // tlg: an anti-aliasing choice that cannot run (TlgSettings::AaCannotRun): its
    // message waits for the overlay, as the settings code may run under
    // imgui_mutex (menu, F8) or before the overlay exists.
    if (initialized) {
        std::string aa_name;
        TlgSettings::AaProblem aa_problem = TlgSettings::AaStopped;
        if (TlgSettings::TakeAaNotice(aa_name, aa_problem)) {
            // What happened and what helps, in the player's words (owner 2026-12-15); the log line has the details.
            const char* format = nullptr;
            switch (aa_problem) {
            case TlgSettings::AaFilesMissing:
                format = TR("%s could not start: some of its files are missing from the game folder. Reinstalling the game puts them back. Anti-aliasing is now set to FSR 3.1.");
                break;
            case TlgSettings::AaNotOnThisCard:
                format = aa_name == "DLSS"
                             ? TR("DLSS needs an NVIDIA RTX graphics card and an up-to-date graphics driver. Anti-aliasing is now set to FSR 3.1.")
                             : TR("%s does not run on this graphics card. Anti-aliasing is now set to FSR 3.1.");
                break;
            case TlgSettings::AaStartFailed:
                format = TR("%s could not start. Updating the graphics driver may help. Anti-aliasing is now set to FSR 3.1.");
                break;
            default:
                format = TR("%s stopped working. FSR 3.1 is used until the game is restarted.");
                break;
            }
            char text[768]; // Format's 48 is too short for these sentences in every language
            std::snprintf(text, sizeof(text), format, aa_name.c_str());
            std::scoped_lock lock{imgui_mutex};
            NoticeLocked(text, 20.0f); // a longer read than most notices
        }
    }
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

    MakeMoveIcons();
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (menu_open) {
        Menu();
    }
    if (TlgSettings::Get().show_fps && !menu_open) {
        FpsCounter();
    }
    if (build_total && !menu_open) {
        ShaderBuildNote();
    }
    if (const auto now = ToastClock::now(); now < toast_until && !menu_open) {
        ToastBox(now);
    }
    if (NoticeActive() && !menu_open) {
        NoticeBox();
    }
    if (TrophyToastOn() && !TlgFun::PhotoModeOn()) {
        TrophyToastBox();
    }
    if (TrustMeterOn() && !menu_open && !TlgFun::PhotoModeOn() &&
        (pause_menu_open || TlgSettings::Get().trust_meter.load() == 1)) {
        TrustMeter();
    }
    PhotoPadSync();
    if (TlgFun::PhotoModeOn() && !menu_open && !photo_help_hidden) {
        PhotoHelpBox();
    }
    if (pause_menu_open && !menu_open && !quit_hold_start) {
        QuitHintBox();
    }
    DoorLabel();
    if (move_bar_open && !menu_open) {
        MoveBarWindow();
    }
    if (AaLabelOn() && !menu_open) {
        const int aa_mode = TlgSettings::AaModeOf();
        const int mode = TlgSettings::AaModeSupported(aa_mode) ? aa_mode : TlgSettings::AaOff;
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
        // Font atlas uploads submit to the graphics queue themselves (and wait for it): under the lock of whoever else submits to it.
        // The wrong lock here raced the renderer's submissions (the queue must not be used by two threads at once; device losses at
        // 120 fps / 4K, merge notes 2026-11-16).
        std::scoped_lock submit_lock{*queue_mutex.load(std::memory_order_acquire)};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace TlgOverlay

// src/probe.c: the PC Settings row was chosen in the game's Options list (game thread). From the
// pause menu the game also leaves its pause: the settings open over the running game.
extern "C" void tlg_door_open(int title) {
    if (!title) {
        tlg_door_end_pause = 1;
    }
    TlgOverlay::door_request = true;
}
