# SPDX-License-Identifier: GPL-2.0-or-later
"""Export and import of configuration presets: a .json file players can share (issues, forums...).

No Qt and no tkinter here: both launchers use it. The file has the layout of a full preset
(presets_current.py) plus a header:

  {"format": "tlg-preset", "version": 1, "game": "CUSA03627", "name": "...", "what": "...",
   "exported": "2026-10-16", "port_version": "...", "settings": {...}, "items": {...}}

settings  keys of the launcher's settings.json (EXPORT_SETTINGS)
items     ids of the table in backports_table.py, the value the game will use, as the table stores it

Never exported, because they depend on the machine or are personal: the VRAM budget, window mode,
languages, game folder, paths, saves, and the AMD workarounds (BLOCK1D, BC_TINY, NO_MSAA) left on
"Automatic" (any item without a default is only written when the player chose a value for it).

Applying goes through the same code as the built-in presets (gfxlogic.py: custom_targets and
apply_targets), so an imported file behaves like a full preset.
"""
import json
import math
import os
import time
from collections import namedtuple
from pathlib import Path

import backports_table
import gfxlogic

FORMAT = 'tlg-preset'
VERSION = 1
GAME = 'CUSA03627'
SUFFIX = '.tlg-preset.json'
MAX_BYTES = 1 << 20

# launcher settings a preset may carry: key -> 'bool' or the allowed values. The GPU readback mode
# (gpu_readbacks) and the readback rows (backports_table.NOT_IN_PRESETS) are Advanced settings:
# never exported, and skipped without a warning in files that still carry them.
EXPORT_SETTINGS = {'vsync': 'bool', 'show_fps': 'bool', 'frame_rate': ('30', '60', '120', 'unlocked')}
NOT_IN_PRESETS_SETTINGS = ('gpu_readbacks',)
SETTING_DEFAULTS = {'show_fps': False, **gfxlogic.SETTING_DEFAULTS}

# ------------------------------------------------------------------ in-game graphics presets
# The in-game menu's presets (gpu/shim/tlg_settings.cpp GraphicsText): the look settings and the
# texture pack as tlg.ini keys. Stock is the game as shipped, Recommended the defaults; the
# player's own are presets/<name>.ini next to tlg.ini ("Save as preset" in the Image tab).
GAME_RECOMMENDED = {'dlaa': '1', 'smaa': '0', 'fsr1': '0', 'sharpen': '1', 'sharpness': '1.75',
                    'shadow_scale': '1', 'fov': '70', 'bloom': '100', 'dof': '100',
                    'motion_blur': '100', 'vignette_add': '0', 'ssao': '100', 'ssr': '100',
                    'game_sharpen': '100', 'shadow_distance': '100', 'trico_feathers': '100',
                    'boy_wind': '100', 'tree_wind': '100', 'fog_distance': '100', 'haze_fringe': '0',
                    'grass_smooth': '1', 'shadow_lite': '0', 'shadow_stagger': '0', 'feather_count': '100', 'fog_detail': '100',
                    'color_adjust': '1', 'color_brightness': '0.00', 'color_contrast': '1.00',
                    'color_saturation': '1.00', 'color_gamma': '1.00', 'lod_bias': '-4', 'aniso': '16',
                    'texture_pack': 'off'}
GAME_STOCK = {**GAME_RECOMMENDED, 'dlaa': '0', 'sharpen': '0', 'lod_bias': '0', 'aniso': '0', 'grass_smooth': '0',
              'haze_fringe': '100', 'color_adjust': '0', 'color_gamma': '1.00'}
# Low-end PC (issues #85, #75): the Stock look (the lightest one) with shadows at 50% of their
# distance, +3-10% FPS on a 4-core stand-in, hardly visible (user's live A/B 2026-11-16), and Lite
# shadows (closest shadow layer left out, +6% in one stand-in run, look approved 2026-11-16). Built in
# on both sides (tlg_settings.cpp ReadPresets); it keeps the player's resolution and frame rate.
# Issue 373: also shadow maps at 1024 (shadow_scale 0, half the game's 2048; the new engine only, the
# Classic renderer keeps 2048): +3 to 11% FPS on a weak AMD laptop chip, the most at low render sizes.
# TLG_LEGACY_LOWEND_SHADOW=1 keeps the game's 2048 in this preset (the old Low-end PC), read the same
# way by the in-game menu (tlg_settings.cpp ReadPresets).
LOWEND_NAME = 'Low-end PC'
LOWEND_SHADOW_1024 = os.environ.get('TLG_LEGACY_LOWEND_SHADOW', '') != '1'
GAME_LOWEND = {**GAME_STOCK, 'shadow_distance': '50', 'shadow_lite': '1',
               **({'shadow_scale': '0'} if LOWEND_SHADOW_1024 else {})}
# Laptop (issue 88): the look for graphics inside the processor, built in on both sides (tlg_settings.cpp LaptopLines): Low-end PC with
# half of the feathers and of the fog's cells, no blur, no contact shadows, no reflections, far shadows redrawn less often. It wants an
# upscaler (dlaa 1). LAPTOP_SETTINGS / LAPTOP_INI: what the new launcher's "Laptop 720p" sets on top (launcher-qml/backend.py).
LAPTOP_NAME = 'Laptop'
GAME_LAPTOP = {**GAME_STOCK, 'dlaa': '1', 'shadow_scale': '0', 'shadow_distance': '50', 'shadow_lite': '1', 'shadow_stagger': '1',
               'motion_blur': '0', 'dof': '0', 'ssao': '0', 'ssr': '0', 'feather_count': '50', 'fog_detail': '50'}
# VSync off: with it a picture that misses its moment waits a whole screen beat more; on a Ryzen 4700U a third of the frame rate was lost.
LAPTOP_SETTINGS = {'resolution': '1280x720', 'frame_rate': '30', 'renderer': 'vulkan', 'vsync': False}
LAPTOP_INI = {**GAME_LAPTOP, 'aa_row': '1', 'upscaler': 'fsr3', 'preset': '3', 'frame_generation': '0'}
BEFORE_LAPTOP = 'before_laptop'  # launcher settings key: {'settings': {...}, 'ini': {key: value or None}}


def on_laptop(settings, ini):
    """The Laptop 720p entry is set up."""
    return all(str(settings.get(k)) == str(v) for k, v in LAPTOP_SETTINGS.items()) and game_preset_matches(ini, GAME_LAPTOP) and \
        all(str(ini.get(k)) == v for k, v in LAPTOP_INI.items() if k not in GAME_LAPTOP)


def enter_laptop(settings, ini):
    """What the entry is about to change is kept in settings, then its settings go in. Returns the tlg.ini values to write."""
    if not on_laptop(settings, ini):
        settings[BEFORE_LAPTOP] = {'settings': {k: settings.get(k) for k in LAPTOP_SETTINGS}, 'ini': {k: ini.get(k) for k in LAPTOP_INI}}
    settings.update(LAPTOP_SETTINGS)
    return dict(LAPTOP_INI)


def leave_laptop(settings, ini):
    """For a pick of another quality: puts back what the entry changed, unless the player changed it since. Returns (tlg.ini values to
    write, tlg.ini keys to take out: the file had none before). Nothing to do when the entry was never picked."""
    saved = settings.pop(BEFORE_LAPTOP, None)
    if not saved:
        return {}, ()
    for k, v in LAPTOP_SETTINGS.items():
        if str(settings.get(k)) == str(v):
            settings.pop(k)  # (none before: the launcher's default counts again)
            if saved['settings'].get(k) is not None:
                settings[k] = saved['settings'][k]
    still = [k for k, v in LAPTOP_INI.items() if str(ini.get(k)) == v]
    return {k: saved['ini'][k] for k in still if saved['ini'].get(k) is not None}, tuple(k for k in still if saved['ini'].get(k) is None)


# Steam Deck: two launcher-only entries in the preset list (the in-game menu cannot change the
# engine; it changes the resolution only through its own Resolution row, issue 368). Both run the Arico Engine (renderer 'vulkan') at 1280x800 with the
# game's own 30 FPS, the Low-end PC look with ambient occlusion and the far landscape kept, motion
# blur off, shadow timing on, and the Steam Deck pair of debug flags (DECK_FLAGS). They differ in
# the upscaler, both at Quality (854x534 drawn): FSR 3.1 has the higher FPS (38.0 vs 34.6 average
# over 20 scenes, 12-17), FSR 4 the cleaner picture. Frame generation off (too low a base rate),
# shadows at 1024 (from Low-end PC, issue 373) and no texture pack.
DECK_SETTINGS = {'resolution': '1280x800', 'frame_rate': '30', 'renderer': 'vulkan'}
# Set by a Deck entry too, but the player may change them and keep the entry (not part of on_deck).
DECK_DEFAULTS = {'display_mode': 'Fullscreen'}
DECK_FLAGS = ('deck_job_sleep', 'deck_sr2_edge')
DECK_LOOK = {**GAME_LOWEND, 'motion_blur': '0', 'shadow_stagger': '1', 'aa_row': '1', 'preset': '1',
             'dlaa': '1', 'frame_generation': '0'}
DECK_FSR4_INI = {**DECK_LOOK, 'upscaler': 'fsr4'}
DECK_INI = DECK_FSR4_INI  # older callers: the default Deck entry


# Issue #112: what the Deck entries set on top of Low-end PC (their tlg.ini extras, the launcher's
# resolution, frame rate and engine, and the Deck flags). Picking a Deck entry saves what these
# were before; picking another preset puts them back, or the defaults below when nothing was saved
# (an older launcher). Without that the Deck's 1280x800 at 30 FPS stayed and the list showed the
# Deck again.
DECK_EXTRA_INI = {k: v for k, v in DECK_FSR4_INI.items() if GAME_LOWEND.get(k) != v and k != 'upscaler'}
# fsr3: the Steam Deck FSR 3.1 entry, removed 2026-12-26 (owner: FSR 4 is the way to play on the Deck).
# A setup made with it still counts as a Deck setup, so picking another preset puts things back.
DECK_UPSCALERS = ('fsr3', 'fsr4')
DECK_LEAVE_INI = {'upscaler': 'dlss', 'aa_row': '1', 'preset': '0', 'frame_generation': '0'}
BEFORE_DECK = 'before_deck'  # launcher settings key: {'settings': {...}, 'ini': {...}, 'flags': {...}}


def on_deck(settings, ini):
    """One of the Deck entries is set up (its settings and tlg.ini extras)."""
    return all(settings.get(k) == v for k, v in DECK_SETTINGS.items()) and \
        ini.get('upscaler') in DECK_UPSCALERS and all(ini.get(k) == v for k, v in DECK_EXTRA_INI.items())


def remember_before_deck(settings, ini):
    """Saves the values a Deck entry is about to change, unless a Deck setup is already on
    (picking it twice, or the other Deck entry, must not save the Deck's own values)."""
    if on_deck(settings, ini):
        return
    flags = settings.get('debug_flags') or {}
    settings[BEFORE_DECK] = {'settings': {k: settings.get(k) for k in (*DECK_SETTINGS, *DECK_DEFAULTS)},
                             'ini': {k: ini[k] for k in (*DECK_EXTRA_INI, 'upscaler') if k in ini},
                             'flags': {k: flags[k] for k in DECK_FLAGS if k in flags}}


def deck_flags_on(settings):
    """Ticks the Deck pair of debug flags (launcher settings debug_flags)."""
    settings['debug_flags'] = {**(settings.get('debug_flags') or {}), **{k: True for k in DECK_FLAGS}}


def leave_deck(settings, ini, defaults):
    """For a pick of another preset: ({setting: value}, {tlg.ini key: value}) that undo the Deck
    entry. Only values that still are the Deck's change; one the player set since stays. The Deck
    flags go back to what they were (unticked when nothing was saved).
    defaults: the launcher's default settings. Drops the saved values."""
    saved = settings.pop(BEFORE_DECK, None) or {}
    saved_settings, saved_ini = saved.get('settings') or {}, saved.get('ini') or {}
    was_deck = on_deck(settings, ini)
    new_settings = {k: saved_settings.get(k) or defaults[k]
                    for k, v in {**DECK_SETTINGS, **DECK_DEFAULTS}.items() if settings.get(k) == v and (k in DECK_SETTINGS or saved)}
    deck_ini = {**DECK_EXTRA_INI, 'upscaler': ini.get('upscaler') if was_deck else None}
    new_ini = {k: saved_ini.get(k, DECK_LEAVE_INI[k])
               for k, v in deck_ini.items() if v is not None and ini.get(k) == v and k in DECK_LEAVE_INI}
    if was_deck or saved:
        saved_flags = saved.get('flags') or {}
        flags = {k: v for k, v in (settings.get('debug_flags') or {}).items() if k not in DECK_FLAGS}
        flags.update(saved_flags)
        settings['debug_flags'] = flags
    return new_settings, new_ini


DECK_NAMES = ('Steam Deck FSR 4',)
DECK_NAME = DECK_NAMES[0]
OLD_DECK_NAMES = ('Steam Deck FSR 3.1',)  # removed 2026-12-26; stays reserved
DECK_INDEX = 4  # the Deck entry's place in launcher_presets, after Stock, Recommended, Low-end PC and Laptop
DECK_INDEXES = (DECK_INDEX,)


def launcher_presets(folder):
    """game_presets with the Steam Deck entry (launcher-only) after the four built-in ones."""
    result = game_presets(folder)
    result[DECK_INDEX:DECK_INDEX] = [(DECK_NAME, DECK_FSR4_INI)]
    return result


def current_preset(presets, ini, settings):
    """The index in launcher_presets of the preset tlg.ini (and, for the Steam Deck entries, the
    launcher's settings) equals, or -1. The Deck entries hold the Low-end PC look too, so of several
    that fit the one that sets the most wins."""
    best = -1
    for index, (_, values) in enumerate(presets):
        if not game_preset_matches(ini, values):
            continue
        if index in DECK_INDEXES and any(settings.get(k) != v for k, v in DECK_SETTINGS.items()):
            continue
        if best < 0 or len(values) > len(presets[best][1]):
            best = index
    return best


def game_presets(folder):
    """[(name, {tlg.ini key: value})]: Stock, Recommended, Low-end PC, Laptop, then the files in `folder`
    by name (the in-game menu's list, tlg_settings.cpp ReadPresets)."""
    result = [('Stock', GAME_STOCK), ('Recommended', GAME_RECOMMENDED), (LOWEND_NAME, GAME_LOWEND), (LAPTOP_NAME, GAME_LAPTOP)]
    for path in sorted(Path(folder).glob('*.ini')):
        values = {}
        try:
            for line in path.read_text(encoding='utf-8').splitlines():
                if '=' in line and not line.lstrip().startswith('#'):
                    key, value = line.split('=', 1)
                    values[key.strip()] = backports_table.current_value(key.strip(), value.strip())
        except OSError:
            continue
        result.append((path.stem, values))
    return result


def save_game_preset(folder, name, ini):
    """Writes `folder`/<name>.ini from tlg.ini (`ini`, a read_ini dict; missing keys are the
    defaults), as the in-game menu's "Save as preset" does (tlg_settings.cpp SaveGraphicsPreset).
    Returns the name as saved, or None when nothing is left of it or it is a built-in preset."""
    clean = ''.join(c for c in name if c.isascii() and (c.isalnum() or c in ' -_')).strip()
    reserved = ('Stock', 'Recommended', LOWEND_NAME, LAPTOP_NAME, 'Laptop 720p', 'Steam Deck', *(n.replace('.', '') for n in (*DECK_NAMES, *OLD_DECK_NAMES)))
    if not clean or clean in reserved:
        return None
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    lines = [f'{key}={ini.get(key, value)}' for key, value in GAME_RECOMMENDED.items()]
    (folder / f'{clean}.ini').write_text('# tlg graphics preset (in-game menu: Image tab; launcher)\n'
                                         + '\n'.join(lines) + '\n', encoding='utf-8')
    return clean


def _same_ini_value(key, current, wanted):
    if current is None:
        current = GAME_RECOMMENDED.get(key)
    if current is None:
        return False
    try:
        return math.isclose(float(current), float(wanted), abs_tol=0.005)
    except ValueError:
        return current == wanted


def game_preset_matches(ini, values):
    """True when tlg.ini (`ini`, a read_ini dict; missing keys are the defaults) holds every value."""
    return all(_same_ini_value(k, ini.get(k), v) for k, v in values.items())


# A problem found while reading a file. fatal: nothing can be applied.
Problem = namedtuple('Problem', 'code detail fatal')

TEXT = {
    'ps_export': 'Export configuration…',
    'ps_import': 'Import configuration…',
    'ps_export_title': 'Export configuration',
    'ps_export_hint': ('Saves your graphics options and fixes in a file you can share. It has nothing of '
                       'your PC (no VRAM budget, window mode, folders or saves).'),
    'ps_name': 'Name',
    'ps_what': 'Description',
    'ps_choose_file': 'Choose the file…',
    'ps_cancel': 'Cancel',
    'ps_filter': 'The Last Guardian configuration (*.tlg-preset.json *.json)',
    'ps_save_title': 'Save the configuration',
    'ps_open_title': 'Choose a configuration file',
    'ps_exported': 'Configuration saved: {path}',
    'ps_export_failed': 'Could not save the file: {detail}',
    'ps_import_title': 'Import configuration',
    'ps_import_body': '“{name}”: {n} options will change.',
    'ps_import_what': 'Description: {what}',
    'ps_import_nothing': '“{name}” matches your current options: nothing to change.',
    'ps_apply': 'Apply',
    'ps_close': 'Close',
    'ps_imported': 'Configuration “{name}” applied: {n} options changed.',
    'ps_profile_imported': 'Profile: custom ({name})',
    'ps_change': '{label}: {old} → {new}',
    'ps_more': '… and {n} more',
    'ps_p_unreadable': 'The file cannot be read: {detail}',
    'ps_p_too_big': 'This is not a configuration file (too big).',
    'ps_p_not_json': 'The file is not valid JSON: {detail}',
    'ps_p_format': 'This is not an The Last Guardian configuration file (the "format" field should be "tlg-preset").',
    'ps_p_version': 'Unsupported file version: {detail}.',
    'ps_p_newer': 'The file is from a newer version of the port ({detail}). Update the launcher first.',
    'ps_p_empty': 'The file has no "settings" or "items" to apply.',
    'ps_p_game': 'Warning: the file is for another game ({detail}); this port is for ' + GAME + '.',
    'ps_p_unknown_item': 'Ignored, unknown option: {detail}',
    'ps_p_unknown_setting': 'Ignored, unknown or machine-specific setting: {detail}',
    'ps_p_bad_item': 'Refused, invalid value: {detail}',
    'ps_p_bad_setting': 'Refused, invalid value: {detail}',
}


# ------------------------------------------------------------------------------------------ export
def _setting_value(settings, key):
    value = settings.get(key, SETTING_DEFAULTS[key])
    return bool(value) if EXPORT_SETTINGS[key] == 'bool' else str(value)


def export_preset(settings, states, name='', what='', port_version='', exported=None):
    """The preset dict (what goes into the file) for the current launcher settings and fix states.
    `states` as Backend.fix_states: {item id: value or None}. Items left on automatic stay out."""
    items = {}
    for item in backports_table.ITEMS:
        if item.id in backports_table.NOT_IN_PRESETS or item.tab == 'Fun':   # cheats are no graphics preset
            continue
        value = backports_table.effective(item, states)
        if value is not None:
            items[item.id] = str(value)
    return {
        'format': FORMAT, 'version': VERSION, 'game': GAME, 'name': str(name).strip(), 'what': str(what).strip(),
        'exported': exported or time.strftime('%Y-%m-%d'), 'port_version': str(port_version or ''),
        'settings': {key: _setting_value(settings, key) for key in EXPORT_SETTINGS},
        'items': items,
    }


def write_preset(preset, path):
    """Writes the file; adds .tlg-preset.json when the name has no .json. Returns the final path."""
    path = Path(path)
    if path.suffix.lower() != '.json':
        path = path.with_name(path.name + SUFFIX)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(preset, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    return path


def default_filename(name):
    safe = ''.join(c if c.isalnum() or c in '-_' else '-' for c in str(name).strip().lower()).strip('-')
    return (safe or 'inamous-config') + SUFFIX


# ------------------------------------------------------------------------------------------ import
def _number(value):
    if isinstance(value, bool):
        raise ValueError('bool')
    if isinstance(value, (int, float)):
        number = float(value)
    elif isinstance(value, str):
        number = float(value.strip())
    else:
        raise ValueError('type')
    if not math.isfinite(number):
        raise ValueError('range')
    return number


def canonical_item_value(item, value):
    """The table's string for `value`, or ValueError when the type or range does not fit the item."""
    if item.vtype == 'bool':
        if value in (True, 1, '1'):
            return '1'
        if value in (False, 0, '0'):
            return '0'
        raise ValueError('bool')
    if item.vtype == 'choice':
        if not isinstance(value, bool):
            value = backports_table.current_value(item.key, value)
        if isinstance(value, (str, int)) and not isinstance(value, bool) and str(value) in [c[0] for c in item.choices]:
            return str(value)
        raise ValueError('choice')
    number = _number(value)
    if not item.lo <= number <= item.hi:
        raise ValueError('range')
    if item.vtype == 'int':
        if number != int(number):
            raise ValueError('int')
        return str(int(number))
    return f'{number:g}' if abs(number) < 1e6 else str(int(round(number)))


def _canonical_setting(key, value):
    kind = EXPORT_SETTINGS[key]
    if kind == 'bool':
        if value in (True, 1) and not isinstance(value, str):
            return True
        if value in (False, 0) and not isinstance(value, str):
            return False
        raise ValueError('bool')
    if isinstance(value, (str, int)) and not isinstance(value, bool) and str(value) in kind:
        return str(value)
    raise ValueError('choice')


def read_preset(path):
    """(preset, problems). preset has the layout of presets_current.CURRENT (settings and items
    validated, ready for gfxlogic.custom_targets) or is None when a fatal problem was found.
    Never raises: a broken file gives a fatal Problem."""
    path = Path(path)
    try:
        if path.stat().st_size > MAX_BYTES:
            return None, [Problem('too_big', '', True)]
        data = json.loads(path.read_text(encoding='utf-8'))
    except json.JSONDecodeError as error:
        return None, [Problem('not_json', str(error), True)]
    except (OSError, UnicodeDecodeError, ValueError, RecursionError) as error:
        return None, [Problem('unreadable', str(error) or type(error).__name__, True)]
    return parse_preset(data, path.name[:-len(SUFFIX)] if path.name.lower().endswith(SUFFIX) else path.stem)


def parse_preset(data, profile=''):
    """Same as read_preset for the loaded JSON value. `profile`: the name to show for the profile."""
    if not isinstance(data, dict) or data.get('format') != FORMAT:
        return None, [Problem('format', '', True)]
    version = data.get('version')
    if isinstance(version, bool) or not isinstance(version, int) or version < 1:
        return None, [Problem('version', repr(version), True)]
    if version > VERSION:
        return None, [Problem('newer', str(version), True)]
    problems = []
    game = data.get('game')
    if game != GAME:
        problems.append(Problem('game', str(game), False))
    raw_settings, raw_items = data.get('settings', {}), data.get('items', {})
    if not isinstance(raw_settings, dict) or not isinstance(raw_items, dict) or not (raw_settings or raw_items):
        return None, problems + [Problem('empty', '', True)]
    settings, items = {}, {}
    by_id = {item.id: item for item in backports_table.ITEMS}
    for key, value in raw_settings.items():
        if key in NOT_IN_PRESETS_SETTINGS:
            continue
        if key not in EXPORT_SETTINGS:
            problems.append(Problem('unknown_setting', str(key), False))
            continue
        try:
            settings[key] = _canonical_setting(key, value)
        except ValueError:
            problems.append(Problem('bad_setting', f'{key} = {_short(value)}', False))
    for item_id, value in raw_items.items():
        if item_id in backports_table.NOT_IN_PRESETS:
            continue
        item = by_id.get(item_id)
        if item is None:
            problems.append(Problem('unknown_item', str(item_id), False))
            continue
        try:
            items[item_id] = canonical_item_value(item, value)
        except ValueError:
            problems.append(Problem('bad_item', f'{item_id} = {_short(value)}', False))
    name = data.get('name') if isinstance(data.get('name'), str) else ''
    what = data.get('what') if isinstance(data.get('what'), str) else ''
    preset = {'id': 'imported', 'names': {'en': name}, 'what': {'en': what},
              'exported': str(data.get('exported', '')), 'game': str(game or ''),
              'port_version': str(data.get('port_version', '')), 'profile': profile or name,
              'settings': settings, 'items': items}
    return preset, problems


def _short(value):
    text = json.dumps(value, ensure_ascii=False) if not isinstance(value, str) else repr(value)
    return text if len(text) <= 40 else text[:37] + '…'


def diff(preset, settings, states):
    """What applying `preset` would change: [(kind, id, old, new)], kind 'setting' | 'item'; values
    are what the game would use (strings; settings as given). Same rule as applying: the targets of
    gfxlogic.custom_targets against the current settings and fix states."""
    want_settings, want_items = gfxlogic.custom_targets(preset)
    changes = []
    for key, wanted in want_settings.items():
        if not gfxlogic.same_setting(key, settings.get(key), wanted):
            changes.append(('setting', key, settings.get(key, SETTING_DEFAULTS.get(key)), wanted))
    by_id = {item.id: item for item in backports_table.ITEMS}
    for item_id, stored in want_items.items():
        if states.get(item_id) != stored:
            item = by_id[item_id]
            changes.append(('item', item_id, backports_table.effective(item, states),
                            backports_table.effective(item, {item_id: stored})))
    return changes


def apply_preset(preset, settings, states):
    """Applies in place through the preset path (gfxlogic.apply_targets); the caller saves."""
    gfxlogic.apply_targets(settings, states, gfxlogic.custom_targets(preset))


# ----------------------------------------------------------------------------------------- texts
def problem_text(problem, t):
    return t('ps_p_' + problem.code, detail=problem.detail)


def _value_text(item, value, t):
    if value is None:
        return t('exp_auto')
    if item is None:
        return t('exp_on') if value is True else t('exp_off') if value is False else str(value)
    if item.vtype == 'bool':
        return t('exp_on') if value == '1' else t('exp_off')
    if item.vtype == 'choice':
        for v, en in item.choices:
            if v == value:
                return en
    return f'{value}{item.unit}'


def change_text(change, t):
    kind, key, old, new = change
    if kind == 'setting':
        try:
            label = t('vram' if key == 'vram_budget_mb' else key)
        except KeyError:
            label = key
        if key == 'frame_rate':
            old, new = t('fps_' + str(old)), t('fps_' + str(new))
            return t('ps_change', label=label, old=old, new=new)
        return t('ps_change', label=label, old=_value_text(None, old, t), new=_value_text(None, new, t))
    item = next(i for i in backports_table.ITEMS if i.id == key)
    label = item.name
    return t('ps_change', label=label, old=_value_text(item, old, t), new=_value_text(item, new, t))


def summary_lines(preset, problems, changes, t, limit=8):
    """(body, lines) for the import confirmation: counts, the first changes, then every problem."""
    name = preset['profile'] or preset['names']['en'] or '?'
    if changes:
        body = t('ps_import_body', name=name, n=len(changes))
    else:
        body = t('ps_import_nothing', name=name)
    if preset['what']['en']:
        body += '\n' + t('ps_import_what', what=preset['what']['en'])
    lines = [change_text(c, t) for c in changes[:limit]]
    if len(changes) > limit:
        lines.append(t('ps_more', n=len(changes) - limit))
    lines += [problem_text(p, t) for p in problems]
    return body, lines
