import re
import sys
sys.path.insert(0, 'C:/Users/Thijs/AppData/Local/Temp/claude/s/538622541300/scratchpad')
import ovl_split as o

D = 'f:/development/HayatoG-tlg_pc/wt-hygiene/port/gpu/shim/'
s = o.s


def take(text, start, end, keep_end=False):
    """Remove text[start-marker .. end-marker) and return (rest, removed)."""
    a = text.index(start)
    b = text.index(end, a) + (len(end) if not keep_end else 0)
    return text[:a] + text[b:], text[a:b]


main = o.cut_main()
chunk = {k: [s[a:b] for a, b in v] for k, v in o.CHUNKS.items()}

# Save dialog state goes with the save code.
main, save_state = take(main, "// The game's save dialogs (sceSaveDataDialog)", 'float base_scale = 1.0f;', keep_end=True)

# Moved to the header: templates, inline TR, the structs the tabs share, the photo slot table.
main, _ = take(main, '// Marks the settings dirty when a widget changed them.\n', '}\n\n')
main, _ = take(main, '// Menu text in the language pack in use', '\n\n')
main, _ = take(main, "// tlg: a row's default and its value on PS4", '};\n\n')
main, _ = take(main, 'template <typename T>\nstd::string Format(', '}\n\n')
main, _ = take(main, 'template <typename T>\nvoid ResetButtons(', '}\n\n')
main, _ = take(main, '// Photo mode buttons (tlg.ini pad_photo_*)', 'static_assert(std::size(PhotoSlots) == std::size(TlgFun::PhotoButtonNames));\n')
for old, new in [(', bool def,\n              std::optional<bool> ps4 = std::nullopt)', ', bool def,\n              std::optional<bool> ps4)'),
                 (', int def, std::optional<int> ps4 = std::nullopt)', ', int def, std::optional<int> ps4)'),
                 ('\n               int def, std::optional<int> ps4 = std::nullopt)', '\n               int def, std::optional<int> ps4)')]:
    assert main.count(old) == 1, old
    main = main.replace(old, new)
main = main.replace('namespace {\n\nstd::mutex imgui_mutex', 'namespace detail {\n\nstd::mutex imgui_mutex', 1)
main = main.replace('} // namespace\n\nvoid Init(', '} // namespace detail\n\nusing namespace detail;\n\nvoid Init(', 1)
main = main.replace('#include "tlg_overlay.h"\n', '#include "tlg_overlay.h"\n#include "tlg_overlay_ui.h"\n', 1)
main = main.replace('// Notice() for code that already holds imgui_mutex (HandleEvent, PadEvent): Notice() itself\n'
                    '// takes the lock and would block forever there.\nvoid NoticeLocked(const std::string& text, float seconds);\n\n', '', 1)
open(D + 'tlg_overlay.cpp', 'w', encoding='utf-8', newline='\n').write(main)

HEAD = '// SPDX-License-Identifier: GPL-2.0-or-later\n'


def write(name, about, body):
    open(D + name, 'w', encoding='utf-8', newline='\n').write(
        HEAD + about + '#include "tlg_overlay_ui.h"\n\n' + body.rstrip() + '\n')


def detail(text):
    return 'namespace TlgOverlay::detail {\n\n' + text.strip() + '\n\n} // namespace TlgOverlay::detail\n'


write('tlg_overlay_image.cpp', '// In-game menu: the Image tab (graphics presets and every look setting).\n', detail(chunk['image'][0]))
write('tlg_overlay_tabs.cpp', '// In-game menu: the Performance, Overlay and Controls tabs (Controls with the sound rows).\n', detail(chunk['tabs'][0]))
write('tlg_overlay_fun.cpp', '// In-game menu: the Tricks tab, the move bar (F12) and the Extras (Fun) tab.\n', detail(chunk['fun'][0]))
write('tlg_overlay_trophies.cpp', '// In-game menu: the Trophies tab and the unlock pop-up.\n', detail(chunk['trophies'][0]))
write('tlg_overlay_save.cpp', "// The game's save dialogs (sceSaveDataDialog) drawn by the menu: state, drawing, input and\n"
      "// the calls the game's thread makes (tlg_overlay.h BeginSaveList ... SaveToast).\n",
      detail(save_state + '\n' + chunk['save'][0]) + '\nnamespace TlgOverlay {\n\nusing namespace detail;\n\n'
      + chunk['save'][1].strip() + '\n\n' + chunk['save'][2].strip() + '\n\n} // namespace TlgOverlay\n')
print('ok', len(main.splitlines()))


def piece(start, end):
    a = s.index(start)
    return s[a:s.index(end, a) + len(end)]


photo = piece('// Photo mode buttons (tlg.ini pad_photo_*)', 'static_assert(std::size(PhotoSlots) == std::size(TlgFun::PhotoButtonNames));\n')
photo = photo.replace('const PhotoSlot PhotoSlots[] = {', 'inline const PhotoSlot PhotoSlots[] = {')
store = piece('// Marks the settings dirty when a widget changed them.\n', '}\n')
tr = piece('// Menu text in the language pack in use', '\n')
marks = piece("// tlg: a row's default and its value on PS4", '};\n')
fmt = piece('template <typename T>\nstd::string Format(', '}\n')
reset = piece('template <typename T>\nvoid ResetButtons(', '}\n')
includes = s[s.index('#include <algorithm>'):s.index('// DejaVu Sans')]
header = HEAD + '''// The in-game menu's inside, shared by its files: tlg_overlay.cpp (state, input, the frame) and
// one file per part (tlg_overlay_image / _tabs / _fun / _trophies / _save.cpp). Not the menu's
// interface: that is tlg_overlay.h.
#pragma once
#include "tlg_overlay.h"

''' + includes.rstrip() + '''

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
''' + photo + '''std::atomic<u32>* ComboSlot(int slot);
void SetOpen(bool value);
float PixelDensity(SDL_WindowID id);

// ---- Rows and widgets (tlg_overlay.cpp) ----
''' + store + '\n' + tr + '\n' + marks + '\n' + fmt + '\n' + reset + '''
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
'''
open(D + 'tlg_overlay_ui.h', 'w', encoding='utf-8', newline='\n').write(header)
