// SPDX-License-Identifier: GPL-2.0-or-later
// The in-game menu's inside, shared by its files: tlg_overlay.cpp (state, input, the frame) and
// one file per part (tlg_overlay_image / _tabs / _fun / _trophies / _save.cpp). Not the menu's
// interface: that is tlg_overlay.h.
#pragma once
#include "tlg_overlay.h"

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

namespace TlgOverlay {

// Notice() for code that already holds imgui_mutex (HandleEvent, PadEvent): Notice() itself
// takes the lock and would block forever there.
void NoticeLocked(const std::string& text, float seconds);

// The save dialogs' input and textures (tlg_overlay_save.cpp), called from tlg_overlay.cpp.
void RetireChoiceTextures();
void UpdateChoiceTextures();
void FinishSaveDialog();
bool HandleSaveEvent(const SDL_Event& event);

namespace detail {

// ---- State (tlg_overlay.cpp) ----
extern std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
extern std::atomic<bool> menu_open, move_bar_open;
extern ImTextureData* move_icons;
extern u32 pad_mask, capture_mask, capture_ignore;
extern int capture_slot;
extern bool quit_key_capture;
extern std::atomic<bool> loading;
extern std::atomic<u32> loading_done, loading_total, background_done, background_total, build_done, build_total;
extern bool dirty; // settings changed while open: saved on close
extern float base_scale;
// Photo mode buttons (tlg.ini pad_photo_*): one button each, capture slots 4 and up.
constexpr int PhotoSlotFirst = 4;
struct PhotoSlot { std::atomic<u32> TlgSettings::Values::*member; u32 fallback; };  // label: TlgFun::PhotoButtonNames
inline const PhotoSlot PhotoSlots[] = {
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
std::atomic<u32>* ComboSlot(int slot);
void SetOpen(bool value);
float PixelDensity(SDL_WindowID id);

// ---- Rows and widgets (tlg_overlay.cpp) ----
// Marks the settings dirty when a widget changed them.
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        dirty = true;
    }

// Menu text in the language pack in use (tlg_lang.h), English without one.

// tlg: a row's default and its value on PS4, shown above its note. No PS4 value: not a PS4 setting
// or not known.
struct Marks {
    std::string def, ps4;
};

template <typename T>
std::string Format(const char* format, T value) {
    char text[48];
    std::snprintf(text, sizeof(text), format, value);
    return text;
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

void Checkbox(const char* label, std::atomic<bool>& value);
void Help(const char* text);
void Help(const char* text, const Marks& marks);
const TlgSettings::Values& Defaults(); // the settings as they are without tlg.ini
std::string OnOff(bool on);
std::string ChoiceLabel(const char* const* labels, const int* values, int count, int value);
float ResetWidth(bool ps4);
bool BeginRows(const char* id);
void Row(const char* label);
void CheckRow(const char* label, std::atomic<bool>& value, const char* help, bool def,
              std::optional<bool> ps4 = std::nullopt);
void ChoiceRow(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
               int count, const char* help, int def, std::optional<int> ps4 = std::nullopt);
void InfoRow(const char* label, const char* text);
void SliderRow(const char* label, std::atomic<int>& value, int lo, int hi, const char* format, const char* help,
               int def, std::optional<int> ps4 = std::nullopt);
void FloatRow(const char* label, std::atomic<float>& value, float lo, float hi, const char* format, const char* help,
              float def);
void FloatSliderRow(const char* label, std::atomic<float>& value, const TlgGraphics::ColorRange& range,
                    const char* help, float def);
std::string OverlayText(); // the performance overlay's text (also the Overlay tab's preview)

// ---- The tabs, one file each ----
void ImageTab();                                                   // tlg_overlay_image.cpp
void PerformanceTab();                                             // tlg_overlay_tabs.cpp
void OverlayTab();
void ControlsTab();
void MakeMoveIcons();                                              // tlg_overlay_fun.cpp
void MoveBarWindow();
void TricksTab();
void FunTab();
bool TrophyToastOn();                                              // tlg_overlay_trophies.cpp
void TrophyToastBox();
void TrophiesTab();

// ---- Save dialogs (tlg_overlay_save.cpp) ----
using SaveClock = std::chrono::steady_clock;
extern std::atomic<bool> choice_active, message_active, choice_retiring;
extern bool progress_on;
extern SaveClock::time_point progress_until, toast_until;
void SaveDialogs();

} // namespace detail
} // namespace TlgOverlay
