#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepare and run The Last Guardian (CUSA03627 v1.03) through the native loader.

Shared by the command line (run_tlg.sh -> `tlg_run.py [seconds]`) and the launcher window
(tlg_launcher.py), so both start the game the same way:
  1. prepare.py / link_modules.py / content_profile.py build out/boot-linked.bin from the game
     folder (eboot 1.03 + the game's libc/Fios2, and libSceNgs2.sprx from the console firmware
     when present: native audio; otherwise the built-in mixer, runtime_ngs2.c); on a CPU without
     the PS4's MOVBE/BMI1/LZCNT/SSE4A, and on Windows for the red-zone protection, isa_rewrite.py
     writes out/isa-rewrite.bin, the instruction sites tlg-probe rewrites;
  2. the TLG defaults below become TLG_* environment variables (each one validated in play);
  3. tlg-probe runs with its output in out/logs/run-<date>.log (last_run.log points to it).
"""
import datetime
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

import backports_table
import game_image
import logtail
import shader_cache
import userdata

# A packaged build (PyInstaller) keeps its folders next to the executable: scripts/, out/, user/.
FROZEN = bool(getattr(sys, 'frozen', False))
PORT_DIR = Path(sys.executable).resolve().parent if FROZEN else Path(__file__).resolve().parent.parent
sys.path.insert(0, str(PORT_DIR / 'scripts'))
import mod_patches  # noqa: E402
REPO_DIR = PORT_DIR.parent
OUT_DIR = PORT_DIR / 'out'


def user_dir():
    """The folder of saves, tlg.ini, mods, backups and GPU caches: TLG_USER_DIR, else the per-user
    pointer file (survives reinstalling; the Qt launcher's Saves screen sets it), else
    <port folder>/user (userdata.py has the rules). Always call this instead of caching it."""
    return userdata.user_dir(PORT_DIR)


def __getattr__(name):  # USER_DIR (the Tk launcher, older code) is the current folder
    if name == 'USER_DIR':
        return user_dir()
    raise AttributeError(name)


LOG_DIR = OUT_DIR / 'logs'
PROBE = OUT_DIR / ('tlg-probe.exe' if os.name == 'nt' else 'tlg-probe')
KEEP_LOGS = 30

# Game language: the engine's own ids (NOT the PS4 system ones), looked up through
# sceSystemServiceParamGetInt(LANG). Each CUSA ships a subset of them; an id it does not ship
# falls back to English (1). Tables swept from the loaded trico_<lang>.psarc.
LANGUAGES_US = {'en': 1, 'pt_BR': 17, 'es_LA': 20, 'fr_CA': 22}
LANGUAGES_EU = {'en': 1, 'fr': 2, 'es_ES': 3, 'de': 4, 'it': 5, 'nl': 6, 'pt_PT': 7, 'ru': 8,
                'fi': 12, 'sv': 13, 'da': 14, 'no': 15, 'pl': 16, 'tr': 19, 'ar': 21}
# Asian discs (CUSA04936 English/Chinese/Korean, #46; CUSA04937): the PS4 system ids, which the
# engine ids follow (ko 9, zh_TW 10, zh_CN 11); one the disc lacks falls back to English.
LANGUAGES_ASIA = {'en': 1, 'ko': 9, 'zh_TW': 10, 'zh_CN': 11}
LANGUAGES_BY_TITLE = {'CUSA03627': LANGUAGES_US, 'CUSA03745': LANGUAGES_EU,
                      'CUSA04936': LANGUAGES_ASIA, 'CUSA04937': LANGUAGES_ASIA}
DEFAULT_LANGUAGE_BY_TITLE = {'CUSA03627': 'es_LA', 'CUSA03745': 'es_ES',
                             'CUSA04936': 'ko', 'CUSA04937': 'zh_TW'}
# Discs added on a player's request but never run here: check_game shows a warning until a log
# confirms. Empty since 2026-12-04 (the Asia disc CUSA04937 counts as supported, user decision).
UNTESTED_TITLES = set()


def game_languages(game_dir=''):
    """The language table (engine ids) the CUSA in game_dir ships; the US one when it is unknown."""
    title = shader_cache.title_id(game_image.safe_files_dir(game_dir)) if game_dir else None
    return LANGUAGES_BY_TITLE.get(title, LANGUAGES_US)


def default_language(game_dir=''):
    """The game language the launcher starts with for the CUSA in game_dir (US by default)."""
    title = shader_cache.title_id(game_image.safe_files_dir(game_dir)) if game_dir else None
    return DEFAULT_LANGUAGE_BY_TITLE.get(title, 'es_LA')


JAPANESE_FALLBACK_LABEL = '日本語 (EU 1.03 text fallback)'


def japanese_fallback_available(game_dir):
    """Only the verified EU 01.03 asset layout; not Japanese-region disc support."""
    if not game_dir or shader_cache.title_id(game_image.safe_files_dir(game_dir)) != 'CUSA03745':
        return False
    try:
        return (mod_patches.game_app_version(game_image.safe_files_dir(game_dir)) == '01.03' and
                all(game_image.has_file(game_dir, name)
                    for name in ('trico_boot.psarc', 'trico_bootp.psarc')))
    except (OSError, ValueError, struct.error):
        return False


# 'ja' is an explicit embedded-asset fallback, not native engine language 0.
GAME_LANGUAGES = {**LANGUAGES_US, **LANGUAGES_EU, **LANGUAGES_ASIA, 'ja': 2}
# The closest choice when the system's language is missing from the disc.
_LANGUAGE_SIBLING = {'pt_BR': 'pt_PT', 'pt_PT': 'pt_BR', 'es_LA': 'es_ES', 'es_ES': 'es_LA',
                     'fr_CA': 'fr', 'fr': 'fr_CA'}
_LANGUAGE_PREFIX = {'en': 'en', 'pt': 'pt_BR', 'es': 'es_LA', 'fr': 'fr', 'de': 'de', 'it': 'it', 'nl': 'nl',
                    'pl': 'pl', 'tr': 'tr', 'ru': 'ru', 'fi': 'fi', 'sv': 'sv', 'da': 'da', 'no': 'no', 'nb': 'no',
                    'nn': 'no', 'ar': 'ar', 'ko': 'ko'}


def system_game_language(environ=None):
    """The game language that follows the system one (LC_ALL, LC_MESSAGES, LANG, then the locale):
    pt_PT/pt_BR, es_ES/es_LA and fr_CA/fr by region; English when this game has no such language."""
    environ = os.environ if environ is None else environ
    code = next((environ[name] for name in ('LC_ALL', 'LC_MESSAGES', 'LANG') if environ.get(name)), '')
    if not code:
        try:
            import locale
            code = locale.getlocale()[0] or ''
        except Exception:
            code = ''
    parts = re.split(r'[_\-.@]', code.strip().lower())
    windows = {'english': 'en', 'portuguese': 'pt', 'spanish': 'es', 'french': 'fr', 'german': 'de',
               'italian': 'it', 'dutch': 'nl', 'polish': 'pl', 'turkish': 'tr', 'russian': 'ru',
               'korean': 'ko', 'chinese': 'zh'}
    language = windows.get(parts[0], parts[0])
    region = parts[1] if len(parts) > 1 else ''
    if language == 'pt':
        return 'pt_PT' if region in ('pt', 'portugal') else 'pt_BR'
    if language == 'es':
        return 'es_ES' if region in ('es', 'spain') else 'es_LA'
    if language == 'fr':
        return 'fr_CA' if region in ('ca', 'canada') else 'fr'
    if language == 'zh':
        return 'zh_TW' if region in ('tw', 'hk', 'mo', 'hant') else 'zh_CN'
    return _LANGUAGE_PREFIX.get(language, 'en')


def game_language_choices(settings):
    """The game language box of the Qt launcher: 'auto', the languages the disc has and the saved
    choice even when the disc lacks it (never changed behind the player's back)."""
    keys = ['auto'] + list(game_languages(settings.get('game_dir', '')))
    if japanese_fallback_available(settings.get('game_dir', '')):
        keys.append('ja')
    choice = settings.get('game_language', 'auto')
    return keys + [choice] if choice in GAME_LANGUAGES and choice not in keys else keys


def resolve_game_language(settings, environ=None):
    """The language key the game gets: the saved choice when the disc has it; 'auto' follows the
    system (or its closest variant); anything else is English, as before."""
    table = game_languages(settings.get('game_dir', ''))
    choice = settings.get('game_language', 'auto')
    if choice == 'ja' and japanese_fallback_available(settings.get('game_dir', '')):
        return 'ja'
    if choice in table:
        return choice
    if choice == 'auto':
        system = system_game_language(environ)
        for key in (system, _LANGUAGE_SIBLING.get(system)):
            if key in table:
                return key
    return 'en'


def language_pack_path(settings):
    """The JSON file of the launcher/menu language pack in use, or None for English (langpack.py)."""
    try:
        import langpack
        return langpack.available().get(langpack.resolve(settings.get('ui_language', 'en')), (None, None))[1]
    except Exception:
        return None


def game_language_environment(settings, environ=None):
    """Select the internal French id plus a non-destructive guest archive mask for Japanese.

    Explicit engine-language overrides still win; a different override disables the mask.
    Never inherit a stale mask from a previous launch when another language is selected.
    """
    environ = os.environ if environ is None else environ
    language = resolve_game_language(settings, environ)
    engine_id = 2 if language == 'ja' else game_languages(settings.get('game_dir')).get(language, 1)
    selected = environ.get('TLG_LANGUAGE', str(engine_id))
    return {'TLG_LANGUAGE': selected,
            'TLG_JAPANESE_FALLBACK': '1' if language == 'ja' and selected == '2' else '0'}


# TLG defaults (see the README options and the reasons in each comment).
DEFAULT_ENV = {
    'TLG_PIPELINE_BINARIES': '0',  # VK_KHR_pipeline_binary crashes on the NVIDIA 595 driver
    'TLG_READBACKS': '2',          # the game reads GPU compute results on the CPU (AsyncMap)
    'TLG_READBACK_LINEAR': '1',    # small/linear render targets back to the CPU: auto exposure (#38, #40)
    'TLG_GC_BUDGET_MB': '7000',    # texture cache budget; higher only piles up old textures (#104)
    # The anti-aliasing comes from tlg.ini (dlaa, upscaler: DLAA, FSR 3.1 or FSR 4 native AA).
    'TLG_JITTER': '1',             # jitter only while DLAA or FSR native AA runs
    'TLG_FRAME_STATS': '1',        # FPS in the log every 5 s (read by bench and scene-check tools)
}
# The launcher's "Advanced logging", for bug reports. Off the write path only: no TLG_WRITE_LOG=1,
# which changes the timing of the writes it logs.
DEBUG_LOG_ENV = {
    'TLG_GPU_LOG': 'info',         # the GPU emulation's own messages (default: warnings only)
    'TLG_STOP_REPORT_MS': '250',   # what every thread does when a frame takes this long
    'TLG_PAGE_HISTORY': '1',       # the latest page tracking changes, for a FAULT LOOP report
    'TLG_PERF_DIAG': '1',          # where the GPU waits go
    'TLG_WRITE_LOG': '2',          # the latest GPU writes to game memory, for a crash report
    'TLG_VK_FAULT': '1',           # which GPU draw faulted on a device lost (VK_EXT_device_fault)
}

# Debug > Flags (launcher only: start-up switches, read once when the game starts). Players turn
# these only when asked in a bug report, never by environment variables.
# (name, variable, value when ticked, value when not ticked, ticked by default); None = not set.
# The logging ones are DEBUG_LOG_ENV split up: Advanced logging ticks them all.
DEBUG_FLAGS = (
    ('log_gpu', 'TLG_GPU_LOG', 'info', None, False),
    ('log_vk_fault', 'TLG_VK_FAULT', '1', None, False),
    ('log_writes', 'TLG_WRITE_LOG', '2', None, False),
    ('log_page_history', 'TLG_PAGE_HISTORY', '1', None, False),
    ('log_perf_diag', 'TLG_PERF_DIAG', '1', None, False),
    ('log_stop_report', 'TLG_STOP_REPORT_MS', '250', None, False),
    ('flag_hdr_hint_rule', 'TLG_HDR_POST_VS', None, '0', True),        # #68, #78: 21:9 HDR hint boxes
    ('flag_bind_guard', 'TLG_BIND_GUARD', None, '0', True),            # load crash family (10-28)
    ('flag_reinit_lock', 'TLG_REINIT_LOCK', None, '0', True),          # #19
    ('flag_fault_nodrain', 'TLG_FAULT_NODRAIN', '1', None, False),     # #38
    ('flag_pipeline_binaries', 'TLG_PIPELINE_BINARIES', '1', '0', False),  # NVIDIA 595 crash
    ('flag_object_motion', 'TLG_OBJECT_MOTION', '1', '0', False),      # ~10% FPS; unguarded reads
    ('flag_granule', 'TLG_RESIDENCY_GRANULE_MB', None, '0', True),    # #79: AMD Windows submit OOM
    ('flag_sema_fast', 'TLG_SEMA_FAST', None, '0', True),            # #41 (@thearturord)
    ('flag_vk_validation', 'TLG_VK_VALIDATION', '1', None, False),     # needs the Vulkan SDK layer
    ('game_tail_climb', 'TLG_TAIL_CLIMB_FIX', '1', None, True),       # PR #171, eboot patch, every GPU
    ('game_trophy_test', 'TLG_TROPHY_TEST', 'next', None, False),     # #60: unlock one trophy after 20 s
    # Possible RDNA2 (older AMD) gains, ports of @YsraEstudos PRs #172-#174; no gain on RDNA4 / RTX.
    ('rdna_memory_priority', 'TLG_MEMORY_PRIORITY', '1', None, False),  # PR #172
    ('rdna_wave64', 'TLG_WAVE64_STAGES', '1', None, False),            # PR #173
    ('rdna_sem_spin', 'TLG_SEM_SPIN', '1', None, False),               # PR #174
    ('rdna_submit_draws', 'TLG_SUBMIT_DRAWS', '1024', None, False),    # PR #174, AMD cards only
    # Steam Deck pair (from @thearturord's Bazzite iGPU work): the Steam Deck entries tick both
    # (preset_share.DECK_FLAGS). Deck 12-17: fights 21.5 -> 27.5 FPS; a desktop loses FPS with it.
    ('deck_job_sleep', 'TLG_JOB_BLOCKED_SLEEP', '1', None, False),
    ('deck_sr2_edge', 'TLG_SR2_EDGE', '1', None, False),               # @thearturord
)
DEBUG_LOG_FLAGS = tuple(flag[0] for flag in DEBUG_FLAGS if flag[0].startswith('log_'))


def debug_flag_on(settings, name):
    """The Flags tab tick of one switch (Advanced logging ticks every logging one)."""
    if name in DEBUG_LOG_FLAGS and settings.get('debug_logging'):
        return True
    default = next(flag[4] for flag in DEBUG_FLAGS if flag[0] == name)
    return bool((settings.get('debug_flags') or {}).get(name, default))


def debug_flags_changed(settings):
    """'name=value' of every switch away from its default, for the log header (empty: none)."""
    return [f'{variable}={(on if debug_flag_on(settings, name) else off) or "unset"}'
            for name, variable, on, off, default in DEBUG_FLAGS
            if debug_flag_on(settings, name) != default]


# The renderer (merge plan M3 (7)): 'default' is this port's renderer; 'vulkan' the engine-to-Vulkan backend
# (TLG_VKB=1), which draws from the engine's own render calls. Read at start (restart to switch).
RENDERERS = ('default', 'vulkan')

# Start-up variables of the default renderer only (read by gpu/shadps4/video_core and its settings, never by the backend):
# not passed while the backend is picked. An explicit TLG_* in the environment still wins.
THEIR_RENDERER_ENV = frozenset((
    'TLG_PIPELINE_BINARIES', 'TLG_GC_BUDGET_MB', 'TLG_JITTER', 'TLG_READBACK_LINEAR',
    'TLG_TEXPACK_DIR', 'TLG_BUFFER_READBACK_STATS', 'TLG_RENDER_RESOLUTION', 'TLG_BACKGROUND_WARMUP',
    'TLG_ARENA_FREE', 'TLG_FAULT_NODRAIN', 'TLG_HDR_POST_VS', 'TLG_MEMORY_PRIORITY', 'TLG_PAGE_HISTORY',
    'TLG_RESIDENCY_GRANULE_MB', 'TLG_SEM_SPIN', 'TLG_SUBMIT_DRAWS', 'TLG_VK_FAULT', 'TLG_WAVE64_STAGES',
    'TLG_OBJECT_MOTION', 'TLG_RB_HOT', 'TLG_FAST_READ_FAULT', 'TLG_GC_BATCH_DOWNLOAD', 'TLG_DEFERRED_READBACK',
    'TLG_STALE_READBACK', 'TLG_PERF_DIAG', 'TLG_WRITE_LOG',
))


def ini_renderer():
    """The renderer line of tlg.ini (the game's settings file, kept by the game's own Save): 'vulkan', 'default', or '' when the
    file has none (issue 188, owner 12-03: the engine choice is also readable from tlg.ini, so any launcher can pick it there)."""
    return read_ini(user_dir() / 'tlg.ini').get('renderer', '')


def arico_fallback():
    """#179: the game found that the Arico Engine cannot run with this disc's code and started again with TLG_ARICO_FALLBACK=1
    (gpu/shim/tlggpu.cpp tlggpu_install_hooks): the Classic Engine for this run, the player's choice stays."""
    return os.environ.get('TLG_ARICO_FALLBACK') == '1'


def backend_on(settings):
    """The engine-to-Vulkan backend is the renderer: TLG_VKB set outside the launcher (wins, both ways), else picked in the launcher, or
    renderer=vulkan in tlg.ini. Either of the two picks it; a file without the line changes nothing (the behaviour before)."""
    if arico_fallback():   # before TLG_VKB: the restarted run inherits the TLG_VKB=1 of the run that failed
        return False
    explicit = os.environ.get('TLG_VKB')
    if explicit is not None and explicit != '':
        return explicit != '0'
    return settings.get('renderer', 'vulkan') == 'vulkan' or ini_renderer() == 'vulkan'


def tall_ui(settings):
    """Frames taller than 16:9 (16:10): the game lays its interface out on a canvas of the frame's shape
    (tlg_patches.py). Only for the engine-to-Vulkan backend, which draws the interface where the game puts it;
    the normal renderer boxes the 1920x1080 interface into the middle itself (it would box it twice).
    Switch TLG_VKB_UI_CANVAS=0: the old behaviour (the 1920x1080 interface stretched over the frame)."""
    return backend_on(settings) and os.environ.get('TLG_VKB_UI_CANVAS', '1') != '0'


def hint_edge(settings):
    """Frames wider than 16:9 (21:9): the game anchors its hint boxes to the right edge of the wider UI canvas
    (tlg_patches.py --hint-edge). Only for the engine-to-Vulkan backend; the normal renderer moves right-hand
    interface pieces to the edge at the draw itself (it would move them twice).
    Switch TLG_VKB_UI_HINT_EDGE=0: the old behaviour (hint boxes where a 1920-wide layout puts them)."""
    return backend_on(settings) and os.environ.get('TLG_VKB_UI_HINT_EDGE', '1') != '0'


def tall_ui_canvas(line):
    """'1920xH' from the resolution patch's line of a taller UI canvas (--tall-ui), else None
    ('Resolution patch UI: ... canvas 1920x1080 -> 1920xH (bytes)'; the wider canvas does not count)."""
    if not line.startswith('Resolution patch UI: ') or ' canvas 1920x1080 -> 1920x' not in line:
        return None
    return line.split()[-2]


# Picking the engine-to-Vulkan backend in the launcher sets these: the boot logos skipped (the owner's test settings of 2026-11-16).
# It no longer sets 4K and unlocked FPS (owner 2026-12-03, issue 188): the player's resolution and frame rate stay as they were.
# It can be changed afterwards; picking the backend again sets it again.
BACKEND_DEFAULTS = {'skip_logos': True}


def their_renderer_flag(name):
    """A Debug > Flags switch of the default renderer only (greyed and not passed with the backend)."""
    return next((variable in THEIR_RENDERER_ENV for flag, variable, *_ in DEBUG_FLAGS if flag == name), False)


DEFAULT_SETTINGS = {
    'renderer': 'vulkan',          # RENDERERS: the Arico Engine (engine-to-Vulkan backend, the default since owner 2026-12-25) or the classic renderer
    'reflex': 'auto',              # NVIDIA Reflex under the backend (TLG_REFLEX): auto (on with DLSS frame generation) | on | boost | off
    # Source tree: the merged game view and the console modules of ~/decomp. Package: the player
    # picks the game folder; libSceNgs2.sprx goes in system_lib/ next to the executable.
    'game_dir': '' if FROZEN else str(REPO_DIR / 'game' / 'CUSA03627'),
    'system_lib_dir': str(PORT_DIR / 'system_lib') if FROZEN else str(REPO_DIR / 'dump' / 'system_lib'),
    'game_language': 'en',
    'texpack_dir': '',             # texture packs folder; empty = texpack_dir()'s default
    'show_fps': False,
    'menu_music': True,            # the launcher plays the game's own menu tune (sce_sys/snd0.at9)
    'update_check': True,          # update_check.py: ask GitHub for a newer release at launcher start
    'ui_language': 'en',           # language pack for launcher + in-game menu: en | auto (system) | pack code
    'skip_logos': False,           # scripts/tlg_patches.py --skip-logos; TLG_SKIP_LOGOS=1 too
    'auto_continue': False,        # TLG_AUTO_START=1 (src/runtime_pad.c): passes the title screen and picks Continue
    'display_mode': 'Windowed',    # Windowed | Borderless | Fullscreen (tlg.ini)
    'vsync': True,
    'level_select': False,         # tlg.ini; tlg_lua.cpp
    'debug_logging': False,        # DEBUG_LOG_ENV
    'debug_flags': {},             # Debug > Flags ticks that differ from DEBUG_FLAGS defaults
    'bench_custom_points': '',     # Debug > Benchmark custom list, kept across launcher restarts (#68)
    'gpu_id': -1,                  # TLG_GPU_ID: index in gpu_list(); -1 = automatic (most video memory)
    'display_name': '',            # TLG_DISPLAY: the game's monitor (display_list name); '' = the main one
    'display_index': -1,           # TLG_DISPLAY_INDEX: its place in display_list (two of one model)
    'vram_budget_mb': 7000,
    'native_audio': True,
    # Mouse and keyboard (tlg.ini; the in-game menu's Controls tab changes the mouse ones too).
    'mouse_enabled': True,
    'mouse_sensitivity': 3.0,
    'mouse_invert_y': False,
    'key_map': {},                 # PS4 button -> 'Key|Mouse Left' (empty: the default)
    'menu_confirm': 'cross',       # cross | circle; menu-only, applied on next launch
    'frame_rate': '30',            # 30 | 60 | unlocked (scripts/tlg_patches.py; TLG_FPS wins)
    'resolution': '1920x1080',     # WxH (scripts/tlg_patches.py; TLG_RESOLUTION wins)
    'gpu_readbacks': '2',          # TLG_READBACKS: 2 precise (the game reads GPU compute results), 0 fast
    'stick_deadzone': 10,          # percent; runtime_pad.c TLG_STICK_DEADZONE
    'stick_deadzone_right': 10,    # percent; TLG_STICK_DEADZONE_RIGHT
    'trigger_threshold': 12,       # percent L2/R2 travel before a press; TLG_TRIGGER_THRESHOLD
    'pad_guid': 'auto',            # SDL GUID of the one controller to use; TLG_PAD_GUID
    'pad_map': {},                 # PS4 button -> SDL gamepad button name(s); TLG_PAD_MAP
    'close_on_play': True,         # Qt launcher: close about 2 s after the game starts
    'reopen_launcher': True,       # ... and open again when the game exits
    # RecompLauncher's settings page (packaging/recomplauncher.json): 'game' starts the game at once,
    # 'launcher' opens this launcher's window first (all its pages). Read only under RECOMPLAUNCHER=1.
    'recomp_start': 'launcher',
}
FRAME_RATES = ['30', '60', '120', 'unlocked']
# 16:9, then ultrawide 21:9 and super ultrawide 32:9 (Hor+ and a widened UI). 32:9 is
# experimental: the game runs, but some overlays sit to the left and menu parts are stretched.
RESOLUTIONS = ['1280x720', '1920x1080', '2560x1440', '3840x2160',
               '2560x1080', '3440x1440', '3840x1600', '5120x2160',
               '3840x1080', '5120x1440', '7680x2160',
               '1280x800', '1920x1200', '2560x1600']
# The frame rate mode prepare() really applied (another eboot build stays at 30).
applied_frame_rate = '30'
# The size the resolution patch really applied (None: the game's own 1920x1080).
applied_resolution = None
# The render size the Quality row applied (None: the output size).
applied_render_resolution = None
# The UI canvas the resolution patch applied ('WxH'; None: the game's own 1920x1080).
applied_ui_canvas = None
# MiB the Garlic heap patch added to the game's GPU heap (0: none); the direct memory grows with it.
applied_garlic_extra = 0

# Keyboard and mouse defaults of src/runtime_pad.c, in its key_map syntax ('|': several).
DEFAULT_KEYS = {
    'cross': 'Space', 'circle': 'Left Shift', 'square': 'E|Mouse Middle', 'triangle': 'Q|Mouse Left',
    'l1': '1', 'r1': '3|Mouse Right', 'l2': 'R', 'r2': 'F', 'l3': 'Z', 'r3': 'C', 'options': 'Return',
    'touchpad_left': 'Tab', 'touchpad_right': 'Backspace', 'up': 'I', 'down': 'K', 'left': 'J', 'right': 'L',
    # No buttons: the left stick, the right stick and the simulated motion sensor (issue #104).
    'move_up': 'W', 'move_down': 'S', 'move_left': 'A', 'move_right': 'D',
    'camera_up': 'Up', 'camera_down': 'Down', 'camera_left': 'Left', 'camera_right': 'Right',
    'tilt_right': 'T', 'tilt_left': 'G', 'shake': 'Y',
    'walk': 'Left Ctrl',  # held: the move keys walk (issue #154)
}
# Synced with tlg.ini both ways: the in-game menu saves them there.
INI_KEYS = ('mouse_enabled', 'mouse_sensitivity', 'mouse_invert_y', 'key_map', 'menu_confirm')


def key_map_spec(mapping):
    """The tlg.ini key_map value: only the buttons that differ from the defaults. A ',' key
    (typed in, or saved by an older launcher) goes out as "Comma": ',' splits the entries."""
    def comma(value):
        return '|'.join('Comma' if part.strip() == ',' else part.strip() for part in value.split('|'))
    mapping = {button: comma(value) for button, value in mapping.items()}
    return ','.join(f'{button}={value.strip()}' for button, value in mapping.items()
                    if button in DEFAULT_KEYS and value.strip() and value.strip() != DEFAULT_KEYS[button])


def parse_key_map(spec):
    mapping = {}
    for entry in (spec or '').split(','):
        button, eq, value = entry.partition('=')
        if eq and button.strip().lower() in DEFAULT_KEYS:
            mapping[button.strip().lower()] = value.strip()
    return mapping


def read_ini(path):
    values = {}
    try:
        for line in Path(path).read_text(encoding='utf-8').splitlines():
            key, eq, value = line.partition('=')
            if eq and not key.startswith('#'):
                values[key.strip()] = value.strip()
    except OSError:
        pass
    return values


def config_path():
    # RecompLauncher (RECOMPLAUNCHER=1): beside tlg.ini in the user folder inside the install, the
    # only place that launcher lets a game write; its settings page edits this file
    # (packaging/recomplauncher.json). Every other start keeps the per-user file.
    if userdata.external_launcher():
        return user_dir() / 'settings.json'
    base = Path(os.environ.get('APPDATA') or os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config')
    return base / 'tlg-launcher' / 'settings.json'


def load_settings():
    settings = dict(DEFAULT_SETTINGS)
    try:
        settings.update(json.loads(config_path().read_text(encoding='utf-8')))
    except (OSError, ValueError):
        pass
    # Once: the Qt launcher stored every switch, defaults included, so deferred_readback=false from
    # before it became the default (2026-10-26) would keep it off. The marker is saved with the next
    # save, so a later choice in the Advanced settings dialog stays.
    if not settings.get('readback_defaults_2026_10'):
        settings.pop('deferred_readback', None)
        settings['readback_defaults_2026_10'] = True
    # Once (issue #104): a budget above the default, stored before 2026-10-29, only lets old textures
    # pile up; it goes back to the default. A lower one (a small card)
    # stays. The marker is saved with the next save, so a later choice stays.
    if not settings.get('budget_default_2026_10'):
        budget = DEFAULT_SETTINGS['vram_budget_mb']
        try:
            settings['vram_budget_mb'] = min(int(settings['vram_budget_mb']), budget)
        except (TypeError, ValueError):
            settings['vram_budget_mb'] = budget
        settings['budget_default_2026_10'] = True
    # Once (2026-11): 5000 was the default until 0.2.0 and throws textures away all the time, so it
    # moves to the default like a new install (7000, sized for the recommended 8 GB card). Any other
    # stored budget was somebody's choice and stays, and so does a later choice. (No graphics memory
    # check here: it started nvidia-smi or vulkaninfo before the window showed and could hold up the
    # first start for seconds.)
    if not settings.get('budget_default_2026_11'):
        if settings.get('vram_budget_mb') == 5000:
            settings['vram_budget_mb'] = DEFAULT_SETTINGS['vram_budget_mb']
        settings['budget_default_2026_11'] = True
    # Once (2026-11-21): the old 'unlocked' (held at the display refresh, at most 120) becomes the
    # stable 120 FPS mode; 'unlocked' is now the experimental mode without a limit, picked anew.
    if not settings.get('frame_rate_2026_11'):
        if settings.get('frame_rate') == 'unlocked':
            settings['frame_rate'] = '120'
        settings['frame_rate_2026_11'] = True
    # Once (owner 2026-12-25): the Arico Engine becomes the default renderer, for players who had the old
    # default stored too (settings.json keeps every key). Nothing else changes: no BACKEND_DEFAULTS, the
    # other settings stay as they were. The launcher says so once (Launcher.arico_notice); switching back
    # later stays, as the marker is saved with the next save.
    if not settings.get('renderer_arico_2026_12'):
        settings['renderer'] = 'vulkan'
        settings['renderer_arico_2026_12'] = True
    # The in-game menu may have changed the mouse since: tlg.ini wins for those keys.
    ini = read_ini(user_dir() / 'tlg.ini')
    try:
        if 'mouse_enabled' in ini:
            settings['mouse_enabled'] = ini['mouse_enabled'] != '0'
        if 'mouse_invert_y' in ini:
            settings['mouse_invert_y'] = ini['mouse_invert_y'] != '0'
        if 'mouse_sensitivity' in ini:
            settings['mouse_sensitivity'] = min(5.0, max(0.1, float(ini['mouse_sensitivity'])))
    except ValueError:
        pass
    if 'key_map' in ini:
        settings['key_map'] = parse_key_map(ini['key_map'])
    if 'menu_confirm' in ini:
        settings['menu_confirm'] = ini['menu_confirm']
    take_menu_resolution(settings, ini)
    return settings


def take_menu_resolution(settings, ini):
    """Issue 368: the in-game menu's Resolution row leaves its pick for the next start in tlg.ini
    (resolution=WxH). It becomes the launcher's own setting here, once, and the line goes: the
    launcher setting stays the one place the size is kept, so a later change in a launcher (or on
    RecompLauncher's page) is never overridden by an old pick."""
    picked = ini.get('resolution')
    if picked is None:
        return
    if picked not in RESOLUTIONS:
        print(f'tlg.ini resolution={picked}: not a listed size, left out', file=sys.stderr, flush=True)
    elif settings.get('resolution') != picked:
        settings['resolution'] = picked
        try:
            save_settings(settings)
        except OSError:
            return   # keep the line: the next start tries again
    try:
        drop_ini_keys(user_dir() / 'tlg.ini', ('resolution',))
    except OSError:
        pass


def menu_confirm(settings):
    value = os.environ.get('TLG_MENU_CONFIRM', settings.get('menu_confirm', 'cross'))
    return 'circle' if value == 'circle' else 'cross'


def save_settings(settings):
    path = config_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(settings, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')


# Messages about the player's game folder the Qt launcher can show; none blocks only as a
# warning in this port (check_game reports missing files and the unbuilt probe).
TEXT = {}
WARNINGS = {'old_version', 'game_code', 'fps_unsupported', 'untested_disc'}   # check_game: shown, but Play stays enabled


def message(key, **fmt):
    return TEXT[key].format(**fmt)


class GameError(RuntimeError):
    """A problem with the player's game files (TEXT key + detail)."""

    def __init__(self, key, detail):
        super().__init__(f'{key}: {detail}')
        self.key, self.detail = key, detail


def blocking(problems):
    """The problems of check_game that keep Play disabled (all but the warnings)."""
    return [problem for problem in problems if problem[0] not in WARNINGS]


def experimental_states(settings):
    """The player's choices of the Qt launcher's Graphics/Fixes switches (tlg.ini + settings)."""
    return backports_table.read_states(read_ini(user_dir() / 'tlg.ini'), settings)


def save_experimental(settings, states):
    """Writes the switches: tlg.ini keys (the in-game menu's own file) and the start-up switches
    kept in settings.json."""
    user_dir().mkdir(parents=True, exist_ok=True)
    backports_table.write_ini(user_dir() / 'tlg.ini', backports_table.ini_updates(states))
    for item in backports_table.ITEMS:
        if item.store == 'launcher':
            settings[item.key] = backports_table.effective(item, states) != '0'
    save_settings(settings)


def check_game(game_dir):
    """Problems that keep the game from starting, as (key, detail) pairs; empty means ready."""
    # A packed game (.zar) is checked by its file list; its small files are extracted for the rest.
    problems = []
    for name in ('eboot.bin', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx',
                 'trico_boot.psarc', 'trico_001.psarc', 'trico_002.psarc', 'trico_003.psarc'):
        if not game_image.has_file(game_dir, name):
            problems.append(('missing', name))
    version = game_version(Path(game_image.safe_files_dir(game_dir)))
    if version is not None:
        problems.append(version)
    title = shader_cache.title_id(game_image.safe_files_dir(game_dir)) if game_dir else None
    if title in UNTESTED_TITLES:
        problems.append(('untested_disc', title))
    if not PROBE.is_file():
        problems.append(('not_built', str(PROBE)))
    return problems


_version_cache = {}


def game_version(game):
    """A check_game warning about eboot.bin, or None when it holds the 1.03 game code the frame
    rate patches expect (or the folder cannot be read). Not update 01.03's game code (the game
    itself refuses to start then, src/probe.c require_game_code): ('old_version', APP_VER) when
    param.sfo is older than update 01.03, else ('game_code', ''). The 1.03 code with changed frame
    rate bytes (another patch or cheat): ('fps_unsupported', ''), the game starts at 30 FPS. The
    bytes decide, not the file hash: 1.03 dumps of other regions and dump tools differ elsewhere
    in the file (#87). Warnings only: a direct start (RecompLauncher) gets the game's own message."""
    try:
        sfo, eboot = game / 'sce_sys' / 'param.sfo', game / 'eboot.bin'
        stamp = (str(game), eboot.stat().st_mtime_ns, eboot.stat().st_size,
                 sfo.stat().st_mtime_ns if sfo.is_file() else 0)
    except OSError:
        return None
    if stamp in _version_cache:
        return _version_cache[stamp]
    result = None
    try:
        import tlg_patches
        elf = tlg_patches.read_eboot_elf(game)
        if not tlg_patches.game_code_fits(elf):   # also None: unreadable or a broken SELF
            result = ('game_code', '')
        elif not tlg_patches.fps_patches_fit(elf):
            result = ('fps_unsupported', '')
        if result and result[0] == 'game_code':
            if sfo.is_file():
                from prepare import sfo as read_sfo
                app_ver = str(read_sfo(sfo.read_bytes()).get('APP_VER', ''))
                if re.fullmatch(r'\d{2}\.\d{2}', app_ver) and app_ver < '01.03':
                    result = ('old_version', app_ver)
    except (OSError, ValueError, ImportError, struct.error):
        result = None
    _version_cache[stamp] = result
    return result


def ngs2_module(settings):
    """libSceNgs2.sprx from the console modules folder of Settings, else from this install's own
    system_lib folder (where the README tells players to put it); None when Native audio is off
    or neither has it. The launcher stores that folder as a full path in the per-user settings.json,
    which outlives the install: a new version unpacked in another folder kept the old install's
    path and played without the module (issue 359), even with the file in the new system_lib."""
    if not settings.get('native_audio', True):
        return None
    for folder in dict.fromkeys(filter(None, (settings.get('system_lib_dir'), DEFAULT_SETTINGS['system_lib_dir']))):
        path = Path(folder) / 'libSceNgs2.sprx'
        if path.is_file():
            return path
    return None


def read_ini(path):
    """The key=value pairs of tlg.ini (empty when the file does not exist yet)."""
    values = {}
    try:
        for line in path.read_text(encoding='utf-8').splitlines():
            if '=' in line and not line.lstrip().startswith('#'):
                key, value = line.split('=', 1)
                values[key.strip()] = backports_table.current_value(key.strip(), value.strip())
    except OSError:
        pass
    return values


def update_ini(path, values):
    """Sets keys in tlg.ini (the in-game menu's file), keeping every other line."""
    lines = path.read_text(encoding='utf-8').splitlines() if path.is_file() else ['# tlg settings']
    seen = set()
    for i, line in enumerate(lines):
        key = line.split('=', 1)[0].strip()
        if key in values:
            lines[i] = f'{key}={values[key]}'
            seen.add(key)
    lines += [f'{k}={v}' for k, v in values.items() if k not in seen]
    path.parent.mkdir(parents=True, exist_ok=True)   # before the game's first run the folder is missing
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def drop_ini_keys(path, keys):
    """Removes keys from tlg.ini, keeping every other line."""
    if not path.is_file():
        return
    lines = path.read_text(encoding='utf-8').splitlines()
    kept = [line for line in lines if '=' not in line or line.split('=', 1)[0].strip() not in keys]
    if len(kept) != len(lines):
        path.write_text(''.join(line + '\n' for line in kept), encoding='utf-8')


# The serial the GPU backend names this game's shader cache after (another region's copy: its
# param.sfo TITLE_ID, read from the game folder).
SHADER_CACHE_SERIALS = ('CUSA03627',)


def shader_cache_serials(settings):
    serial = shader_cache.title_id(game_image.safe_files_dir(settings['game_dir'])) if settings.get('game_dir') else None
    return sorted({*SHADER_CACHE_SERIALS, *([serial] if serial else [])})


def gpu_user_dir():
    """Where the GPU backend keeps its caches (shaders, pipelines): the saves folder, on every OS.
    TLG_GPU_USER_DIR moves it."""
    return Path(os.environ.get('TLG_GPU_USER_DIR') or user_dir())


def shader_cache_size(settings):
    """Bytes of compiled shaders this game has on disk (launcher/shader_cache.py has the paths)."""
    return shader_cache.size(shader_cache_serials(settings), gpu_user_dir())


def clear_shader_cache(settings):
    """Deletes this game's compiled shaders: the next start rebuilds them (longer load, some
    stutter at first). Saves, settings and logs stay. Returns (bytes freed, [(path, error)])."""
    return shader_cache.clear(shader_cache_serials(settings), gpu_user_dir())


def python_command(script):
    """How to run one of scripts/*.py: the packaged executable runs them itself (--script)."""
    if FROZEN:
        return [sys.executable, '--script', str(script)]
    return [sys.executable, str(script)]


def attach_stdio():
    """A windowed Windows executable starts without sys.stdout; inherited pipes still exist."""
    if os.name != 'nt':
        return
    import ctypes
    import msvcrt
    for name, std in (('stdout', -11), ('stderr', -12)):
        if getattr(sys, name) is not None:
            continue
        stream = None
        handle = ctypes.windll.kernel32.GetStdHandle(std)
        if handle and handle != ctypes.c_void_p(-1).value:
            try:
                stream = open(msvcrt.open_osfhandle(handle, os.O_WRONLY), 'w', encoding='utf-8',
                              errors='replace', buffering=1)
            except OSError:
                stream = None
        setattr(sys, name, stream or open(os.devnull, 'w'))


NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0)  # no console flashing for the scripts


def run_script(argv):
    """--script <path> [args]: runs a preparation script inside the packaged executable."""
    import runpy
    attach_stdio()
    script = Path(argv[0])
    sys.argv = [str(script), *argv[1:]]
    sys.path.insert(0, str(script.parent))
    try:
        runpy.run_path(str(script), run_name='__main__')
    except SystemExit as stop:
        return stop.code if isinstance(stop.code, int) else (0 if stop.code is None else 1)
    except Exception as error:  # noqa: BLE001  never PyInstaller's "unhandled exception" dialog
        import traceback
        traceback.print_exc(file=sys.stderr)
        print(f'{script.name}: {error}', file=sys.stderr, flush=True)  # last line: the reason
        return 1
    return 0


def frame_rate(settings):
    """The requested frame rate mode: TLG_FPS, else the launcher's setting."""
    return os.environ.get('TLG_FPS') or str(settings.get('frame_rate', '30'))


def vsync(settings):
    """VSync: TLG_VSYNC (0/1, tests), else the launcher's setting."""
    value = os.environ.get('TLG_VSYNC')
    return value != '0' if value else bool(settings['vsync'])


def resolution(settings):
    """The requested render and output size "WxH": TLG_RESOLUTION, else the launcher's setting."""
    return os.environ.get('TLG_RESOLUTION') or str(settings.get('resolution', '1920x1080'))


# The Quality row (tlg.ini preset, TlgSettings::Preset): the render size is the output size divided
# by this on each side. Supersampling (5, 6) renders larger than the output (experimental).
PRESET_SCALES = (1.0, 1.5, 1.7, 2.0, 3.0, 1 / 1.5, 0.5)
PRESET_KEYS = ('preset_native', 'preset_quality', 'preset_balanced', 'preset_performance',
               'preset_ultra', 'preset_super150', 'preset_super200')


def quality_preset(ini):
    """The tlg.ini Quality row (0 Native AA .. 6 Supersampling 200%); TLG_UPSCALE_PRESET wins."""
    value = os.environ.get('TLG_UPSCALE_PRESET') or ini.get('preset', '0')
    try:
        preset = min(max(int(value), 0), len(PRESET_SCALES) - 1)
    except ValueError:
        return 0
    # Supersampling removed from the menus (user 2026-11-10): old files load it as Off.
    return 0 if supersampling(preset) else preset


def render_resolution(size, preset):
    """The render size "WxH" of a quality preset for an output size (each side rounded to even,
    as TlgSettings::PresetRenderSize), or None at Native AA."""
    if preset <= 0:
        return None
    width, height = (int(n) for n in size.split('x'))
    scale = PRESET_SCALES[preset]
    return f'{int(width / scale / 2 + 0.5) * 2}x{int(height / scale / 2 + 0.5) * 2}'


def supersampling(preset):
    return preset in (5, 6)


def resolution_label(size):
    """'3440x1440 (21:9)': ultrawide sizes are 64:27 (2560x1080) or 43:18 (3440x1440), sold as 21:9."""
    width, height = (int(n) for n in size.split('x'))
    ratio = width / height
    name = ('32:9, experimental' if ratio > 3.4 else '21:9' if ratio > 2.2 else '16:9' if ratio > 1.7
            else '16:10')
    return f'{width} × {height} ({name})'


def mods_dir():
    """TLG_MODS_DIR, else user_dir()/mods (created empty on first use so the player sees where
    to drop shadPS4/GoldHEN cheat XML files)."""
    directory = Path(os.environ.get('TLG_MODS_DIR') or user_dir() / 'mods')
    directory.mkdir(parents=True, exist_ok=True)
    return directory


def mods_config():
    return Path(os.environ.get('TLG_MODS_CONFIG') or user_dir() / 'mods.json')


def list_mods(settings):
    """[(key, name, note, enabled)] for the Mods tab: every shadPS4/GoldHEN cheat XML found in
    the mods folder for this game's version, with its current enabled state (the file's own
    isEnabled, unless mods.json overrides it). An untouched mods folder lists nothing selected."""
    from tlg_patches import TITLE_IDS
    app_version = mod_patches.game_app_version(game_image.safe_files_dir(settings['game_dir']))
    found = mod_patches.external_patches(mods_dir(), app_version, TITLE_IDS)
    selected = {key for key, _, _ in mod_patches.external_selection(found, mods_config())}
    return [(key, meta.get('Name'), meta.get('Note', ''), key in selected) for key, _, meta in found]


def set_mod_enabled(key, enabled):
    """Updates mods.json: moves key into enabled/disabled, out of the other list."""
    path = mods_config()
    try:
        data = json.loads(path.read_text()) if path.is_file() else {}
    except (OSError, ValueError):
        data = {}
    on, off = set(data.get('enabled', [])), set(data.get('disabled', []))
    (on if enabled else off).add(key)
    (off if enabled else on).discard(key)
    path.write_text(json.dumps({'enabled': sorted(on), 'disabled': sorted(off)}, indent=2))


class GameFileError(RuntimeError):
    """A game file is another version than the game needs (link_modules.py 'GAME FILE:' line)."""


def prepare(settings, log=print):
    """Builds out/boot-linked.bin, out/content.bin and out/patches.bin (frame rate patches and
    any enabled mod); returns the module list that was linked."""
    global applied_frame_rate, applied_resolution, applied_render_resolution, applied_garlic_extra
    global applied_ui_canvas
    applied_resolution = None
    applied_render_resolution = None
    applied_ui_canvas = None
    applied_garlic_extra = 0
    # Values derived on the previous start ("Apply and restart" inherits the environment) are
    # derived again from the new options; an explicit TLG_RENDER_RESOLUTION still wins.
    for key in os.environ.pop('TLG_DERIVED', '').split(','):
        os.environ.pop(key, None)
    # A Resolution pick made in game while a launcher window stayed open (its settings were loaded
    # before the pick) counts for this start too (issue 368).
    take_menu_resolution(settings, read_ini(user_dir() / 'tlg.ini'))
    game = game_image.files_dir(settings['game_dir'])  # a .zar: its extracted small files
    # The Quality row (tlg.ini): the render size below (DLSS / FSR upscale) or above (supersampling,
    # experimental, with the GPU heap above 4 GiB) the output size.
    render = render_resolution(resolution(settings), quality_preset(read_ini(user_dir() / 'tlg.ini')))
    if backend_on(settings) and os.environ.get('TLG_VKB_UPSCALE') == '0':
        # Issue 188: the backend upscales too (native_vkb_aa.h UpscalePs: DLSS / FSR in place of the game's enlarge pass, else the game's own
        # pass). Switch TLG_VKB_UPSCALE=0: the old way, the game renders at the output size under the backend.
        render = None
    scripts = PORT_DIR / 'scripts'
    modules = ['libc.prx', 'libSceFios2.prx']
    ngs2 = ngs2_module(settings)
    if ngs2:
        modules.append(str(ngs2))
    # Which audio the game gets, and from which file (issue 359: the folder of Settings or this install's system_lib).
    log(f'Audio: console module {ngs2}' if ngs2 else
        'Audio: built-in mixer (Native audio off, or no libSceNgs2.sprx in the console modules folder or system_lib)')
    steps = [
        [*python_command(scripts / 'prepare.py'), game, '--out', str(OUT_DIR)],
        [*python_command(scripts / 'link_modules.py'), game, '--out', str(OUT_DIR), '--modules', *modules],
        [*python_command(scripts / 'content_profile.py'), game, '--out', str(OUT_DIR)],
        [*python_command(scripts / 'tlg_patches.py'), game, '--out', str(OUT_DIR), '--mode', frame_rate(settings),
         '--mods-dir', str(mods_dir()), '--mods-config', str(mods_config()), '--resolution', resolution(settings),
         *(['--render-resolution', render] if render else []),
         *(['--skip-logos'] if settings.get('skip_logos') else []),
         *(['--tall-ui'] if tall_ui(settings) else []),
         *(['--hint-edge'] if hint_edge(settings) else []),
         '--menu-confirm', menu_confirm(settings)],
    ]
    # Debug > Flags eboot patches (tail climb fix) are applied here, before the game starts.
    step_env = dict(os.environ)
    if debug_flag_on(settings, 'game_tail_climb'):
        step_env.setdefault('TLG_TAIL_CLIMB_FIX', '1')
    for step in steps:
        result = subprocess.run(step, cwd=str(scripts), capture_output=True, text=True,
                                creationflags=NO_WINDOW, env=step_env)
        if result.returncode:
            text = result.stderr.strip() or result.stdout.strip()
            gap = next((line for line in text.splitlines() if line.startswith('GAME FILE: ')), None)
            if gap:
                raise GameFileError(gap[len('GAME FILE: '):])
            name = next(Path(arg).name for arg in step if arg.endswith('.py'))
            raise RuntimeError(f'{name}: {text}')
        for line in result.stdout.splitlines():
            log(line)
            if line.startswith('Frame rate: ') and line.endswith(' patch writes'):
                applied_frame_rate = line.split()[2]
            if line.startswith('Resolution patch resolution: '):
                applied_resolution = line.split()[-2]  # '... 1920x1080 -> WxH (bytes)'
            if line.startswith('Resolution patch render size: '):
                applied_render_resolution = line.split()[-1]
            applied_ui_canvas = tall_ui_canvas(line) or applied_ui_canvas
            if line.startswith('Patch garlic: '):
                words = line.split()  # '... GPU heap 2816 -> N MB (bytes)'
                applied_garlic_extra = int(words[-3]) - int(words[-5])
    isa_table(log)
    return modules


ISA_TABLE = OUT_DIR / 'isa-rewrite.bin'


def dev_toolchain():
    """A dev run on Windows loads the game's DLLs (SDL3, FFmpeg, libc++) from MSYS2's clang64\\bin: MSYS2_ROOT, else
    msys2_root in tools/dev/paths.local.json (the build's own machine paths), else C:\\msys64. None when frozen, not
    Windows, or the folder is missing (without it the probe stops with "SDL3.dll not found" popups)."""
    if os.name != 'nt' or FROZEN:
        return None
    root = os.environ.get('MSYS2_ROOT')
    if not root:
        try:
            root = json.loads((PORT_DIR / 'tools' / 'dev' / 'paths.local.json').read_text(encoding='utf-8')).get('msys2_root')
        except (OSError, ValueError):
            root = None
    toolchain = Path(root or r'C:\msys64') / 'clang64' / 'bin'
    return toolchain if toolchain.is_dir() else None


def with_dev_toolchain(env):
    toolchain = dev_toolchain()
    if toolchain:
        env['PATH'] = str(toolchain) + os.pathsep + env.get('PATH', '')
    return env


def probe_env():
    """The environment tlg-probe needs to start: on Linux the libraries packaged with the port
    (SDL3, FFmpeg, ...) live in out/lib, and the frozen launcher's own LD_LIBRARY_PATH (PyInstaller's
    _internal) is replaced by the one it had at start; a Windows dev run gets MSYS2's DLL folder (dev_toolchain)."""
    env = with_dev_toolchain(os.environ.copy())
    if os.name != 'nt':
        original = env.pop('LD_LIBRARY_PATH_ORIG', None) if FROZEN else env.get('LD_LIBRARY_PATH')
        bundled = OUT_DIR / 'lib'
        paths = [str(bundled)] if bundled.is_dir() else []
        if original:
            paths.append(original)
        if paths:
            env['LD_LIBRARY_PATH'] = os.pathsep.join(paths)
        else:
            env.pop('LD_LIBRARY_PATH', None)
    else:
        # A dev launcher on Windows (not started from an MSYS2 shell) runs every tlg-probe call,
        # also --cpu-features, with the toolchain's DLLs (SDL3, FFmpeg, libc++) on PATH; without
        # them Windows shows a "SDL3.dll was not found" dialog for each call.
        toolchain = Path(os.environ.get('MSYS2_ROOT', r'C:\msys64')) / 'clang64' / 'bin'
        if not FROZEN and toolchain.is_dir():
            env['PATH'] = str(toolchain) + os.pathsep + env.get('PATH', '')
    return env


def pad_tool():
    """out/tlg-pad-tool(.exe): the launcher's Controller page reads controllers through it; None if absent."""
    path = OUT_DIR / ('tlg-pad-tool.exe' if os.name == 'nt' else 'tlg-pad-tool')
    return path if path.is_file() else None


def gpu_list():
    """The graphics cards Vulkan finds, as (name, type) in the game's own order (TLG_GPU_ID index):
    out/tlg-gpu-capabilities --list (tools/gpu_capabilities.c). Empty when the tool is missing or fails."""
    tool = OUT_DIR / ('tlg-gpu-capabilities.exe' if os.name == 'nt' else 'tlg-gpu-capabilities')
    if not tool.is_file():
        return []
    try:
        out = subprocess.run([str(tool), '--list'], capture_output=True, text=True, timeout=10,
                             **(detach_options() if os.name == 'nt' else {})).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    cards = []
    for line in out.splitlines():
        parts = line.split('	')
        if len(parts) == 3 and parts[0].isdigit():
            cards.append((parts[1], parts[2]))
    return cards


def display_list():
    """The monitors as the game's SDL sees them, in its order (TLG_DISPLAY_INDEX), as dicts with index,
    main, size, hz and name: out/tlg-pad-tool --displays (tools/pad_tool.c). Empty when the tool is
    missing or fails."""
    tool = pad_tool()
    if not tool:
        return []
    try:
        out = subprocess.run([str(tool), '--displays'], capture_output=True, text=True, timeout=10,
                             env=pad_tool_env(), **(detach_options() if os.name == 'nt' else {})).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    displays = []
    for line in out.splitlines():
        parts = line.split('\t')
        if len(parts) == 5 and parts[0].startswith('display ') and parts[0][8:].isdigit():
            displays.append({'index': int(parts[0][8:]), 'main': parts[1] == '1', 'size': parts[2],
                             'hz': int(parts[3]) if parts[3].isdigit() else 0, 'name': parts[4]})
    return displays


def recomp_window(settings=None, env=None):
    """True when RecompLauncher started --play and its page asks for the full launcher window."""
    if not userdata.external_launcher(env):
        return False
    settings = load_settings() if settings is None else settings
    return settings.get('recomp_start') == 'launcher'


def play_command():
    """The command that starts the game with the saved launcher settings and no launcher window, as
    one line to paste in Steam ("Add a Non-Steam Game", then Properties > Target / Launch options)."""
    if FROZEN:
        parts = [str(Path(sys.executable).resolve()), '--play']
    else:
        parts = [str(Path(sys.executable).resolve()), str(Path(__file__).resolve().parent / 'tlg_launcher.py'), '--play']
    if os.name == 'nt':
        return subprocess.list2cmdline(parts)
    import shlex
    return shlex.join(parts)


def music_tool():
    """out/tlg-music-tool(.exe): plays the launcher's menu music; None if absent."""
    path = OUT_DIR / ('tlg-music-tool.exe' if os.name == 'nt' else 'tlg-music-tool')
    return path if path.is_file() else None


def menu_music_file(settings):
    """The game's own menu tune, the one the PS4 home screen and shadPS4's game list play; None
    when the game folder is not set or has none (the launcher then stays silent)."""
    game = game_image.safe_files_dir(settings.get('game_dir'))
    path = Path(game) / 'sce_sys' / 'snd0.at9' if game else None
    return path if path and path.is_file() else None


def pad_tool_env():
    return probe_env()


def cpu_missing_sets(log=print):
    """Instruction sets `tlg-probe --cpu-features` reports missing ([] when complete); None when the
    probe could not tell (it did not start: the table is then built anyway, see isa_table). A CPU
    that lacks a set nothing can rewrite (AVX and older) stops here (exit 20) with the probe's reason.
    The probe gets the same library path as the game (out/lib in the Linux package)."""
    try:
        result = subprocess.run([str(PROBE), '--cpu-features'], stdin=subprocess.DEVNULL, capture_output=True,
                                text=True, timeout=30, creationflags=NO_WINDOW, env=probe_env())
    except (OSError, subprocess.SubprocessError):
        return []  # no probe yet: check_game reports it
    if result.returncode == 20:
        raise RuntimeError(result.stdout.strip() or 'this CPU cannot run the game')
    for line in result.stdout.splitlines():
        if line.startswith('CPU: missing '):
            return [name.strip() for name in line[len('CPU: missing '):].split(',') if name.strip()]
        if line.startswith('CPU: complete'):
            return []
    detail = (result.stderr or result.stdout).strip().splitlines()
    log(f'CPU check failed (exit {result.returncode}): {detail[-1] if detail else "no output"}; '
        'building the instruction rewrite table anyway')
    return None


def red_zone_wanted(env=None):
    """Windows red-zone protection (scripts/red_zone.py, from iss_pc #29/#41): on by default on
    Windows, TLG_RED_ZONE_REWRITE=0 turns it off; on Linux only TLG_RED_ZONE_REWRITE=1 (tests)
    turns it on."""
    env = os.environ if env is None else env
    policy = env.get('TLG_RED_ZONE_REWRITE') or ''
    return policy != '0' if os.name == 'nt' else policy == '1'


def isa_table(log=print):
    """ps4_core ISA rewrite (upstream gow3_pc #129): on a CPU without MOVBE, BMI1, LZCNT or SSE4A
    the probe replaces those instructions in the image, from the table scripts/isa_rewrite.py
    writes (iced-x86). TLG_ISA_REWRITE=1 (every set) or a list such as TLG_ISA_REWRITE=sse4a builds
    it on any CPU (testing), =0 never. The same table carries the red-zone protection
    (red_zone_wanted), so on Windows it is always built; the script keeps a table that already
    matches the image. A failed table is reported and the probe then explains what is missing."""
    policy = os.environ.get('TLG_ISA_REWRITE') or ''
    red_zone = red_zone_wanted()
    if not red_zone:
        ISA_TABLE.unlink(missing_ok=True)  # always matches the boot-linked.bin just written
    missing = cpu_missing_sets(log)
    # None (unknown) builds it too: the probe only rewrites the sets this CPU really lacks.
    if not ((policy and policy != '0') or (policy != '0' and (missing is None or missing)) or red_zone):
        return
    scripts = PORT_DIR / 'scripts'
    result = subprocess.run([*python_command(scripts / 'isa_rewrite.py'), str(OUT_DIR / 'boot-linked.bin'),
                             '--out', str(OUT_DIR), *(['--red-zone'] if red_zone else [])], cwd=str(scripts),
                            capture_output=True, text=True, creationflags=NO_WINDOW)
    if result.returncode:
        ISA_TABLE.unlink(missing_ok=True)
    for line in (result.stdout + result.stderr).splitlines():
        log(line)


def window_icon():
    """The port's icon (launcher/tlg.png) as BMP, SDL's built-in format, in out/; None if absent."""
    source = PORT_DIR / 'launcher' / 'tlg.png'
    target = OUT_DIR / 'window_icon.bmp'
    try:
        if source.is_file() and (not target.is_file() or target.stat().st_mtime < source.stat().st_mtime):
            from PIL import Image  # optional: without Pillow the window keeps the default icon
            OUT_DIR.mkdir(parents=True, exist_ok=True)
            Image.open(source).convert('RGB').resize((128, 128)).save(target)
        return target if target.is_file() else None
    except Exception:
        return None


def texpack_dir(settings):
    """The texture packs folder: the one picked in the launcher, else the tools' output folder
    in a dev run (texpack.py make), else texpack/ in the user folder (the game's own default)."""
    if settings.get('texpack_dir'):
        return Path(settings['texpack_dir'])
    if not FROZEN and (OUT_DIR / 'texpack').is_dir():
        return OUT_DIR / 'texpack'
    return user_dir() / 'texpack'


def texture_packs(folder):
    """Pack names in `folder`: subfolders with an index.txt, sorted as the game lists them."""
    folder = Path(folder)
    if not folder.is_dir():
        return []
    return sorted(entry.name for entry in folder.iterdir() if (entry / 'index.txt').is_file())


# tlg.ini upscaler names, as TlgSettings::UpscalerName (gpu/shim/tlg_settings.cpp)
INI_UPSCALERS = ('off', 'fsr3', 'fsr4', 'fsr411', 'taa', 'dlss', 'xess')


def ini_int(ini, key, default):
    """A tlg.ini number as the game reads it (TlgSettings::Set: C atoi; a key that is not there keeps the default)."""
    if key not in ini:
        return default
    match = re.match(r'[ \t\n\v\f\r]*([+-]?[0-9]+)', ini[key])
    return int(match.group(1)) if match else 0


# The files each AI feature loads next to the game (gpu/shadps4/video_core/renderer_vulkan/vk_dlss.cpp: the bridge and NVIDIA's runtime beside the
# executable; nvngx_dlssg.dll is DLSS frame generation's). FSR 3.1 and FSR frame generation are built into the game: nothing to install.
DLSS_FILES = ('tlg_dlss.dll', 'nvngx_dlss.dll') if os.name == 'nt' else ('libtlg_dlss.so',)
DLSS_FG_FILES = DLSS_FILES + (('nvngx_dlssg.dll',) if os.name == 'nt' else ())
# The FSR version each renderer runs: the Vulkan backend's portable FSR 3.1.4 (vkb_fsr_fg.cpp, the AA's FSR 3.1), the classic renderer's FSR 3.1.6 bridge
FSR_VERSION = {'vulkan': '3.1.4', 'default': '3.1.6'}


def missing_files(names, folder=None):
    """The names in `names` that are not files in `folder` (the game's folder, out/, by default)."""
    folder = Path(folder) if folder is not None else OUT_DIR
    return [n for n in names if not (folder / n).is_file()]


def fsr4_installed(env=None):
    """FSR 4's model files: TLG_FSR4_DIR, else the fsr4_shaders folder next to the launcher (as game_env passes it)."""
    env = os.environ if env is None else env
    folder = Path(env['TLG_FSR4_DIR']) if env.get('TLG_FSR4_DIR') else PORT_DIR / 'fsr4_shaders'
    return folder.is_dir() and any(folder.iterdir())


def loaded_upscaler(ini):
    """The upscaler the game itself loads from tlg.ini (TlgSettings::Load, before the card checks): a name it does not
    know keeps its default (fsr3); a file from before the AA row (no aa_row), and every upscaler but off, fsr3, fsr4,
    taa and xess (dlss, fsr411), load as dlss; anti-aliasing off (dlaa=0) loads as off. XeSS's card check (a fall back to
    FSR 3.1 where it cannot run) comes later, in the renderer, and is not part of this rule. Not mirrored: the environment overrides
    TLG_UPSCALER / TLG_DLAA (test runs), and spaces before a key (read_ini strips them, the game does not)."""
    upscaler = ini.get('upscaler', 'fsr3')
    if upscaler not in INI_UPSCALERS:
        upscaler = 'fsr3'
    if ini_int(ini, 'aa_row', 0) == 0 or upscaler not in ('off', 'fsr3', 'fsr4', 'taa', 'xess'):
        upscaler = 'dlss'
    if ini_int(ini, 'dlaa', 1) == 0 and upscaler != 'off':
        upscaler = 'off'
    return upscaler


def backend_aa_env(settings, ini):
    """The Video page's Anti-aliasing and Frame generation rows for the engine-to-Vulkan backend
    (TLG_VKB_AA / TLG_VKB_FG, gpu/native/native_vkb_aa.cpp). The backend draws at the output size
    (no upscaler), so the row's choice is its anti-aliasing. The choice is what the game itself loads
    from tlg.ini (loaded_upscaler), so every value the file can hold reaches the backend: dlss as DLAA,
    fsr3, fsr4, taa, xess and off as they are (xess: XeSS on Windows, native AA or the upscale of the Quality row; where XeSS cannot run, Linux included,
    the backend hands it to FSR 3.1 with a notice) (the backend says it when it has no AA for one, and runs
    FSR 3.1: owner, pull request 51, "The game is never left without AA"). With nothing chosen yet (no
    aa_row in tlg.ini: a fresh launch) the backend decides (TLG_VKB_AA=auto: DLAA if DLSS is
    installed, else FSR 4 on an RDNA 4 card, else FSR 3.1; owner, pull request 51). Frame generation:
    the row's 1 = DLSS, 2 = FSR (as TLG_FG for the normal renderer), with or without an anti-aliasing (the
    backend makes its depth and motion inputs itself when the AA is off, F2b note 115), off at a 30 FPS game
    rate. TLG_VKB_AA_CHOICE=0: the old table (only dlss, fsr3, fsr4 reached the backend)."""
    env = {}
    # tlg.ini dlss_supported / dlss_fg_supported are the default renderer's own DLSS checks: they never run with the
    # backend (which loads DLSS through its own glue, tlg_dlss.dll), so they say nothing here
    if os.environ.get('TLG_VKB_AA_CHOICE', '1') == '0':
        if ini.get('aa_row', '0') in ('0', ''):
            choice = 'auto'
        elif ini.get('dlaa', '1') in ('0', ''):
            choice = 'off'
        else:
            choice = ini.get('upscaler', 'dlss')
        aa = {'auto': 'auto', 'dlss': 'dlaa', 'fsr3': 'fsr3', 'fsr4': 'fsr4'}.get(choice)
    else:
        loaded = loaded_upscaler(ini)
        if ini_int(ini, 'aa_row', 0) == 0 and loaded != 'off':
            aa = 'auto'                     # nothing chosen yet (fresh launch, or a tlg.ini from before the row)
        else:
            aa = 'dlaa' if loaded == 'dlss' else loaded
    blocked = settings.get('frame_rate') == '30' or ini.get('fps_limit') == '30'
    fg = {'1': 'dlss', '2': 'fsr'}.get(ini.get('frame_generation', '0')) if not blocked else None
    if aa:
        env['TLG_VKB_AA'] = aa
    if fg:
        env['TLG_VKB_FG'] = fg
    return env


def reflex_env(settings):
    """The launcher's Reflex row for the engine-to-Vulkan backend (gpu/native/vkb_core/vkb_reflex.h, TLG_REFLEX): auto sets nothing (the
    backend runs Reflex while DLSS frame generation runs), on = 1, boost, off = 0 (not even asked for at device creation)."""
    value = {'on': '1', 'boost': 'boost', 'off': '0'}.get(str(settings.get('reflex', 'auto')))
    return {'TLG_REFLEX': value} if value else {}


def gpu_card(settings=None):
    """(vendor, device, name) of the card the game will use (the GPU choice, else the game's own pick):
    out/tlg-gpu-capabilities --card. None when the tool is missing or fails."""
    tool = OUT_DIR / ('tlg-gpu-capabilities.exe' if os.name == 'nt' else 'tlg-gpu-capabilities')
    if not tool.is_file():
        return None
    env = dict(os.environ)
    if settings is not None and int(settings.get('gpu_id', -1)) >= 0:
        env['TLG_GPU_ID'] = str(int(settings['gpu_id']))
    try:
        out = subprocess.run([str(tool), '--card'], capture_output=True, text=True, timeout=10, env=env,
                             **(detach_options() if os.name == 'nt' else {})).stdout
        vendor, device, name = out.splitlines()[0].split('\t', 2)
        return int(vendor, 16), int(device, 16), name
    except (OSError, subprocess.SubprocessError, ValueError, IndexError):
        return None


def first_aa_pick(card, ini, env=None):
    """The anti-aliasing the launcher selects while the player has chosen none (owner 2026-12-15):
    DLSS on an NVIDIA RTX card with the DLSS files in place (and no failed DLSS check in tlg.ini),
    else FSR 4 on an RX 9000 card (RDNA 4, PCI 0x75xx: there it runs fast) with its files, else FSR 3.1."""
    vendor, device, name = card
    if (vendor == 0x10de and 'RTX' in name.upper() and not missing_files(DLSS_FILES)
            and ini.get('dlss_supported') != '0'):
        return 'dlss'
    if vendor == 0x1002 and (device & 0xff00) == 0x7500 and fsr4_installed(env) and ini.get('fsr4_supported') != '0':
        return 'fsr4'
    return 'fsr3'


def select_first_aa(settings=None):
    """With no anti-aliasing chosen yet (tlg.ini without aa_row, anti-aliasing not turned off), writes
    first_aa_pick as the choice, so the launcher shows it and the game runs it. Returns the pick, or None
    (a choice exists, or the card is unknown: the game then runs its own default)."""
    path = user_dir() / 'tlg.ini'
    ini = read_ini(path) if path.is_file() else {}
    if ini_int(ini, 'aa_row', 0) != 0 or ini.get('dlaa', '1') in ('0', ''):
        return None
    card = gpu_card(settings)
    if card is None:
        return None
    pick = first_aa_pick(card, ini)
    update_ini(path, {'aa_row': 1, 'upscaler': pick})
    print(f'Anti-aliasing: none chosen yet; selected {pick} for {card[2]}', flush=True)
    return pick


def build_env(settings, extra=None):
    env = dict(os.environ)
    for key, value in DEFAULT_ENV.items():
        env.setdefault(key, value)  # explicit TLG_* in the environment always win
    env['TLG_GC_BUDGET_MB'] = os.environ.get('TLG_GC_BUDGET_MB', str(int(settings['vram_budget_mb'])))
    env['TLG_READBACKS'] = os.environ.get('TLG_READBACKS', str(settings.get('gpu_readbacks', '2')))
    env['TLG_MENU_CONFIRM'] = menu_confirm(settings)
    env['TLG_STICK_DEADZONE'] = os.environ.get(
        'TLG_STICK_DEADZONE', f"{int(settings.get('stick_deadzone', 10)) / 100:.2f}")
    env['TLG_STICK_DEADZONE_RIGHT'] = os.environ.get(
        'TLG_STICK_DEADZONE_RIGHT', f"{int(settings.get('stick_deadzone_right', settings.get('stick_deadzone', 10))) / 100:.2f}")
    env['TLG_TRIGGER_THRESHOLD'] = os.environ.get(
        'TLG_TRIGGER_THRESHOLD', f"{int(settings.get('trigger_threshold', 12)) / 100:.2f}")
    env.setdefault('TLG_PAD_GUID', str(settings.get('pad_guid') or 'auto'))
    pad_map = settings.get('pad_map') or {}
    if pad_map:
        env.setdefault('TLG_PAD_MAP', ','.join(f'{button}={names}' for button, names in pad_map.items()))
    env.update(game_language_environment(settings))
    pack = language_pack_path(settings)
    if pack:
        env['TLG_LANG_PACK'] = str(pack)   # in-game menu texts (gpu/shim/tlg_lang.h)
    # Without the console module the port's own mixer (runtime_ngs2.c) plays the audio.
    env['TLG_NGS2'] = 'native' if ngs2_module(settings) else 'hle'
    env['TLG_CONFIG'] = str(user_dir() / 'tlg.ini')
    if 'TLG_TEXPACK_DIR' not in env:
        env['TLG_TEXPACK_DIR'] = str(texpack_dir(settings))
    # FSR 4 native AA: the game runs in the data folder; the model ships next to the launcher.
    fsr4 = PORT_DIR / 'fsr4_shaders'
    if 'TLG_FSR4_DIR' not in env and fsr4.is_dir():
        env['TLG_FSR4_DIR'] = str(fsr4)
    # A dev run on Windows loads the game's DLLs (SDL3, FFmpeg, libc++) from the MSYS2 toolchain;
    # without it on PATH the game exits before its first log line.
    with_dev_toolchain(env)
    # Window name and app id (matches tlg-pc.desktop for Alt+Tab and the dock) and icon.
    env.setdefault('TLG_APP_NAME', 'The Last Guardian')
    env.setdefault('TLG_APP_ID', 'tlg-pc')
    icon = window_icon()
    if icon:
        env.setdefault('TLG_WINDOW_ICON', str(icon))
    # The present limiter never lets more frames through than the patched engine rate; unlocked
    # flips as soon as a frame is ready (480 Hz vblank) up to the display refresh or the menu limit.
    env['TLG_ENGINE_FPS'] = {'30': '30', '60': '60', '120': '120'}.get(applied_frame_rate, '240')
    # 30/60: a 240 Hz vblank shows a late frame ~4 ms late instead of a whole 60 Hz vblank later
    # (bench 2026-10-25: frames over 1.5x median 360 -> 13 in the garden); the limiter keeps the
    # flips at the engine rate (driver.cpp PresentThread).
    # Unlocked (2026-11-21, parallel-passes-research.md section 14): a 1000 Hz tick (presents land within 1 ms; no 120 ceiling:
    # GetFrameLimit applies only to the 480 Hz tick) and the game moves its world by the real frame time (TLG_GAME_STEP=raw: the
    # engine's smoothed step cut to 1/360 s made camera moves judder above 60 FPS; owner play OK).
    env.setdefault('TLG_VBLANK_HZ', '1000' if applied_frame_rate == 'unlocked' else '240')
    if applied_frame_rate == 'unlocked':
        env.setdefault('TLG_GAME_STEP', 'raw')
    elif applied_frame_rate == '120':
        # 120 (2026-11-21): the game's own step while it holds 120, the real frame time while it runs below (TLG_GAME_STEP=auto); the 240 Hz
        # tick stays (its slots match 120 exactly). Heaviest save, frames below 120: off by > 20 % 26.6 -> 11.7 %; at 120 the same.
        env.setdefault('TLG_GAME_STEP', 'auto')
    # The game renders natively at the patched size: the upscaler stays off (vk_temporal_upscaler).
    if applied_resolution:
        env['TLG_RESOLUTION_PATCH'] = applied_resolution
    else:
        # "Apply and restart" inherits the environment: a size patched on the previous launch must
        # not stay when this one runs at the game's own 1920x1080 (issue 368: the in-game
        # Resolution row reads the running size from it).
        env.pop('TLG_RESOLUTION_PATCH', None)
    # The UI canvas (tlg_lua.cpp: where the subtitles go on it).
    if applied_ui_canvas:
        env['TLG_UI_CANVAS'] = applied_ui_canvas
    else:
        env.pop('TLG_UI_CANVAS', None)
    # The Quality row: the game renders at this size and DLSS / FSR (or the game's own pass)
    # scales it to the output (vk_temporal_upscaler, TlgSettings::EngineUpscaleMode).
    env.pop('TLG_DERIVED', None)
    if applied_render_resolution:
        env['TLG_RENDER_RESOLUTION'] = applied_render_resolution
        env['TLG_DERIVED'] = 'TLG_RENDER_RESOLUTION'
    else:
        env.pop('TLG_RENDER_RESOLUTION', None)
    # The larger Garlic heap comes out of direct memory (runtime_memory.c: 5056 MiB retail).
    if applied_garlic_extra:
        env.setdefault('TLG_DMEM_MB', str(5056 + applied_garlic_extra))
    restart = f'"{sys.executable}" --play' if FROZEN else f'"{sys.executable}" "{Path(__file__).resolve()}"'
    env.setdefault('TLG_RESTART_COMMAND', restart)
    # The debug server (gpu/native/native_debug_server: /status, /marker, /stats ... on 127.0.0.1) runs with the
    # Vulkan backend, as in the old port; TLG_DEBUG_SERVER_PORT set outside wins, 0 turns it off.
    if backend_on(settings):
        env.setdefault('TLG_DEBUG_SERVER_PORT', '7777')
    # Auto continue: past the title screen to Continue without a key press (TLG_AUTO_START set outside wins).
    if settings.get('auto_continue'):
        env.setdefault('TLG_AUTO_START', '1')
    # Headless test runs (TLG_HEADLESS, development) never restart: a game that asks for one
    # (sceSystemServiceLoadExec, e.g. after its engine gave up at start) just ends, instead of
    # relaunching in a loop.
    if env.get('TLG_HEADLESS', '0') not in ('', '0'):
        env['TLG_RESTART_COMMAND'] = ''
    # Linux package: the libraries built with the port (SDL3, FFmpeg, ...) are in out/lib, never the
    # frozen launcher's own (PyInstaller's _internal).
    if os.name != 'nt':
        libraries = probe_env().get('LD_LIBRARY_PATH')
        if libraries:
            env['LD_LIBRARY_PATH'] = libraries
        else:
            env.pop('LD_LIBRARY_PATH', None)
        # The game restarts through this launcher (TLG_RESTART_COMMAND, also after the end credits).
        # With these it counts as a child of the running launcher and skips setting up its library
        # path: tkinter then fails on libBLT.2.5.so.8.6 (issue #25).
        env['PYINSTALLER_RESET_ENVIRONMENT'] = '1'
        for key in [key for key in env if key.startswith('_PYI_')]:
            del env[key]
    # Shaders and pipelines beside the saves (the GPU reads it when it starts; before, Linux used
    # shadPS4's ~/.local/share/shadPS4 and Windows <saves>/user).
    env['TLG_GPU_USER_DIR'] = str(gpu_user_dir())
    # Start-up switches the player changed in the Qt launcher (TLG_<name>=0/1); untouched ones add
    # nothing, and TLG_* set outside the launcher win.
    env.update(backports_table.environment(experimental_states(settings), os.environ))
    # The readback batch (@b3ndoi) is the graphics setting readback_batch now (default off,
    # 2026-10-23); TLG_BUFFER_READBACK_BATCH_MB still forces a size. Its statistics stay on at
    # 60 FPS and unlocked.
    if applied_frame_rate in ('60', '120', 'unlocked'):
        env.setdefault('TLG_BUFFER_READBACK_STATS', '1')
    # Debug > Flags; TLG_* set outside the launcher still win.
    for name, variable, on, off, _ in DEBUG_FLAGS:
        value = on if debug_flag_on(settings, name) else off
        if value is not None and variable not in os.environ:
            env[variable] = value
    if int(settings.get('gpu_id', -1)) >= 0:
        env.setdefault('TLG_GPU_ID', str(int(settings['gpu_id'])))
    if settings.get('display_name'):
        env.setdefault('TLG_DISPLAY', str(settings['display_name']))
        env.setdefault('TLG_DISPLAY_INDEX', str(int(settings.get('display_index', -1))))
    if arico_fallback():   # what build_env gave the Arico run is inherited: not for the Classic Engine
        for key in [key for key in env if key.startswith('TLG_VKB_')] + ['TLG_FRAMES_IN_FLIGHT', 'TLG_DEBUG_SERVER_PORT']:
            env.pop(key, None)
        env['TLG_VKB'] = '0'
    # The renderer (M3 (7)): with the backend, the default renderer's own variables are left out.
    if backend_on(settings):
        env.setdefault('TLG_VKB', '1')
        # One frame in flight (the CPU prepares the next frame while the GPU draws this one): what every backend measurement and
        # owner play ran with (tools/dev/play_start.ps1); the launcher had left the frame gate's default 0 (owner, 2026-11-21:
        # "more fps when you launch it"). TLG_FRAMES_IN_FLIGHT set outside wins.
        env.setdefault('TLG_FRAMES_IN_FLIGHT', '1')
        for key in THEIR_RENDERER_ENV:
            # Issue 188: the render size of the Quality row is the backend's too (native_vkb_aa.h UpscalePs); TLG_VKB_UPSCALE=0 holds it back as before
            if key not in os.environ and not (key == 'TLG_RENDER_RESOLUTION' and os.environ.get('TLG_VKB_UPSCALE') != '0'):
                env.pop(key, None)
        # the Video page's anti-aliasing / frame generation (TLG_VKB_AA / TLG_VKB_FG set outside win)
        for key, value in backend_aa_env(settings, read_ini(user_dir() / 'tlg.ini')).items():
            env.setdefault(key, value)
        for key, value in reflex_env(settings).items():   # the Reflex row (TLG_REFLEX set outside wins)
            env.setdefault(key, value)
    if extra:
        env.update(extra)
    return env


# What the models archive holds; written next to it (trico_other.txt), so an older archive is built
# again. 1 = ICO horns only (no stamp file), 2 = horns and the foxtail toy, 3 = also the empty hint
# pictures for keyboard button icons (guide_slots.py, issue #136). The in-game menu reads it too
# (tlg_overlay.cpp models_version).
# 4 = also the pause menu's Exit row layout (menu_rows.py, issue #164), made from the player's disc.
# 5 = also the Exit row's animated models (same file): without them the row never shows.
# 6 = those models with their own part labels: the same labels as the originals crash Options.
# 7 = also the start menu's Exit row layout (same file).
# 8 = the Exit row's own shape per language, a little wider: the disc's cuts off the first letter.
# 9 = that shape for the language the game runs in only (the English one shows nothing in other
#     languages, issue #164); the stamp's second word is that language, built again on a change.
# 10 = the ICO horns' new shape and colour.
# 11 = the horns' colour fade without bands (the picture in the game's tile order).
# 12 = the horns without a glow of their own (they shone in the dark).
# 13 = the horns smoother, matte, and hair around each root as a part of its own (icohair).
MODELS_VERSION = 13
MOD_MODEL_KEYS = ('mod_horns', 'mod_foxtail')   # the mods that need the models


def build_mod_models(data, force=False, game_dir=None, language=None):
    """Mods > ICO horns and Foxtail toy: builds our own models (foxtail.py, horns included) into
    <user>/mods-builtin, where the game mounts them. Only called when the player turns one of them on.
    language: the game's TLG_LANGUAGE number (the Exit row's shape follows it); None = the saved one.
    Returns None or the error text."""
    models = Path(data) / 'mods-builtin' / 'trico_other.psarc'
    stamp = models.with_suffix('.txt')
    try:
        words = stamp.read_text().split() if stamp.is_file() else []
        current = int(words[0]) if words else (1 if models.is_file() else 0)
    except ValueError:
        words, current = [], 0
    try:
        import menu_rows
        if language is None:
            language = game_language_environment(load_settings())['TLG_LANGUAGE']
        code = menu_rows.language_code(language)
    except Exception:  # noqa: BLE001 - the English shape then, as before
        code = ''
    built_for = words[1] if len(words) > 1 else ''
    if current >= MODELS_VERSION and built_for == code and models.is_file() and not force:
        return None
    try:
        import foxtail
        import guide_slots
        import ico_horns
        import menu_rows
        rows, version = {}, MODELS_VERSION
        try:   # from the player's own disc; without it the menus have no Exit row (tlg_lua.cpp)
            rows = menu_rows.build(game_dir or load_settings()['game_dir'], code)
        except Exception as error:  # noqa: BLE001 - tried again at the next start
            print(f'Mods: no Exit row files: {error}')
            version = MODELS_VERSION - 1
        models.parent.mkdir(parents=True, exist_ok=True)
        ico_horns.write_psarc(str(models), {**foxtail.build(), **guide_slots.build(), **rows})
        stamp.write_text(f'{version} {code}\n' if code else f'{version}\n')   # the game reads the number
        return None
    except Exception as error:  # never blocks the game: only the ICO horns and the foxtail stay away
        print(f'Mods: could not build the models: {error}')
        return str(error)


def new_log():
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    log = LOG_DIR / f'run-{datetime.datetime.now():%Y%m%d-%H%M%S}.log'
    latest = OUT_DIR / 'last_run.log'
    try:
        if latest.is_symlink() or latest.exists():
            latest.unlink()
        latest.symlink_to(log)
    except OSError:
        pass
    for old in sorted(LOG_DIR.glob('run-*.log'), reverse=True)[KEEP_LOGS:]:
        old.unlink(missing_ok=True)
    return log


def desktop_env():
    """Environment for the programs the launcher opens for the player (browser, file manager): never
    the frozen launcher's LD_LIBRARY_PATH (a browser started with it loads PyInstaller's libraries
    and dies silently)."""
    env = os.environ.copy()
    if os.name != 'nt' and FROZEN:
        original = env.pop('LD_LIBRARY_PATH_ORIG', None)
        if original:
            env['LD_LIBRARY_PATH'] = original
        else:
            env.pop('LD_LIBRARY_PATH', None)
    return env


def open_external(target):
    """Opens a URL or a local path with the system's handler, detached from the launcher.
    Returns True when a handler was started."""
    target = str(target)
    try:
        if os.name == 'nt':
            os.startfile(target)  # noqa: S606 (the player's own link or folder)
            return True
        opener = 'open' if sys.platform == 'darwin' else 'xdg-open'
        subprocess.Popen([opener, target], env=desktop_env(), stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        return True
    except OSError:
        try:
            import webbrowser
            return bool(webbrowser.open(target))
        except Exception:
            return False


def console_options():
    """Windows: no console window for the game (tlg-probe is a console program; started from the windowless launcher
    Windows opened one for it). Its output goes to the log file either way."""
    return {'creationflags': subprocess.CREATE_NO_WINDOW} if os.name == 'nt' else {}


def detach_options():
    """Popen options that make the game an independent process: closing the launcher (or its
    terminal) does not reach it. Linux: its own session. Windows: its own process group, no console."""
    if os.name == 'nt':
        return {'creationflags': subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.DETACHED_PROCESS}
    return {'start_new_session': True}


def raise_open_file_limit():
    """Linux: lifts the open-file limit to its hard maximum; the game inherits it. A desktop session
    starts programs with a soft limit of 1024 (systemd DefaultLimitNOFILESoft), which the GPU code can
    pass while it loads the pipeline cache (iss_pc 2cbcb28: SDL then failed to create the window)."""
    if os.name == 'nt':
        return
    try:
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        if hard != resource.RLIM_INFINITY and soft < hard:
            resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
    except (ImportError, OSError, ValueError):
        pass


def game_running():
    """True while a tlg-probe (the game) runs, started by any launcher. False when that cannot be told."""
    try:
        if os.name == 'nt':
            out = subprocess.run(['tasklist', '/FI', f'IMAGENAME eq {PROBE.name}', '/NH'], capture_output=True,
                                 text=True, timeout=10, creationflags=NO_WINDOW).stdout
            return PROBE.name.lower() in out.lower()
        return subprocess.run(['pgrep', '-x', PROBE.name], capture_output=True, timeout=10).returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def build_info():
    """'Build: <commit> (<release>)' for the top of every game log, Advanced logging or not.
    Package: the VERSION file (line 1 the release name, line 2 'commit <sha>'). Source tree: git.
    report.current_version reads the commit back from this line."""
    release, commit = '', ''
    try:
        lines = (PORT_DIR / 'VERSION').read_text(encoding='utf-8').splitlines()
        release = lines[0].strip() if lines else ''
        for line in lines[1:]:
            if line.startswith('commit '):
                commit = line[7:].strip()
    except (OSError, UnicodeDecodeError):
        pass
    if not commit and not FROZEN:
        try:
            commit = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=str(REPO_DIR), capture_output=True,
                                    text=True, timeout=5).stdout.strip()
            dirty = subprocess.run(['git', 'status', '--porcelain', '--untracked-files=no'],
                                   cwd=str(REPO_DIR), capture_output=True, text=True, timeout=5).stdout
            if commit and dirty.strip():
                release = (release + ' ' if release else '') + 'local changes'
        except Exception:  # noqa: BLE001 - a missing build line must never stop a game start
            pass
    return f"Build: {commit or 'unknown'}" + (f' ({release})' if release else '')


def launch(settings, seconds=0, extra_env=None, detached=False, header=()):
    """Writes the in-game settings, starts the game; returns (process, log path).
    The game always writes straight into the log file (after the header lines): a pipe that only
    the launcher reads stalls the game once its buffer fills and the launcher is gone. Follow the
    file with logtail.LogTail and wait() for the exit code. detached=True (Qt launcher): the game
    also runs in its own session, so closing the launcher never reaches it."""
    data = user_dir()
    data.mkdir(parents=True, exist_ok=True)
    key_map = settings.get('key_map') or {}
    update_ini(data / 'tlg.ini', {
        'display_mode': str(settings['display_mode']).lower(),  # the game's keys: windowed|borderless|fullscreen
        'vsync': int(vsync(settings)),
        'show_fps': int(bool(settings['show_fps'])),
        'level_select': int(bool(settings.get('level_select', False))),
        'mouse_enabled': int(bool(settings.get('mouse_enabled', True))),
        'mouse_sensitivity': f"{float(settings.get('mouse_sensitivity', 3.0)):.2f}",
        'mouse_invert_y': int(bool(settings.get('mouse_invert_y', False))),
        'menu_confirm': settings.get('menu_confirm', 'cross'),
        'key_map': key_map_spec(key_map) if isinstance(key_map, dict) else str(key_map),
    })
    select_first_aa(settings)   # --play and a launcher that never showed the Video page
    ini = read_ini(data / 'tlg.ini')
    env = build_env(settings, extra_env)
    # built once per MODELS_VERSION and game language: the hint pictures (issue #136) and the Exit
    # row (#164) need it too
    build_mod_models(data, game_dir=settings['game_dir'], language=env.get('TLG_LANGUAGE'))
    log = new_log()
    try:   # saves copied aside before every start; never blocks the game
        import savemanager
        note = savemanager.backup_before_play(data)
    except Exception as error:  # noqa: BLE001
        note = f'Save backup failed, starting anyway: {error}'
    if note:
        print(note, flush=True)
    cmd = [str(PROBE), str(OUT_DIR / 'boot-linked.bin'), '--app0', settings['game_dir'],
           '--user', str(data), '--content-profile', str(OUT_DIR / 'content.bin'),
           '--patches', str(OUT_DIR / 'patches.bin'), '--timeout', str(int(seconds))]
    if ISA_TABLE.is_file():
        cmd += ['--isa-rewrite', str(ISA_TABLE)]
    raise_open_file_limit()
    with open(log, 'wb') as out:   # the child keeps its own copy of the descriptor
        out.write((build_info() + '\n').encode('utf-8'))   # always, Advanced logging or not
        if backend_on(settings):
            out.write(b'Renderer: engine-to-Vulkan backend (TLG_VKB=1)\n')
        out.write(''.join(line + '\n' for line in header).encode('utf-8'))
        if settings.get('debug_logging'):
            out.write(b'Advanced logging: on\n')
        changed = debug_flags_changed(settings)
        if changed:
            out.write(('Debug flags: ' + ' '.join(changed) + '\n').encode('utf-8'))
        out.flush()
        process = subprocess.Popen(cmd, cwd=str(data), env=env,
                                   stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                                   **(detach_options() if detached else console_options()))
    return process, log


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    attach_stdio()
    seconds = int(argv[0]) if argv and argv[0].isdigit() else 0
    settings = load_settings()
    if os.environ.get('TLG_GAME_DIR'):
        settings['game_dir'] = os.environ['TLG_GAME_DIR']
    if argv[:1] == ['--clear-shader-cache']:
        freed, failures = clear_shader_cache(settings)
        print(f'Cache de shaders: {shader_cache.human_size(freed)} liberados', flush=True)
        for path, error in failures:
            print(f'Not deleted (in use? close the game): {path}: {error}', file=sys.stderr)
        return 1 if failures else 0
    if os.environ.get('TLG_NGS2') == 'hle':
        settings['native_audio'] = False
    problems = check_game(settings['game_dir'])
    for kind, detail in problems:
        label = ('Build first' if kind == 'not_built'
                 else 'Install update 01.03, the game does not start without it' if kind in ('old_version', 'game_code')
                 else 'Runs at 30 FPS: eboot.bin was changed by another patch' if kind == 'fps_unsupported'
                 else 'Warning' if kind in WARNINGS else 'Missing')
        print(f'{label}: {detail}' if detail else label, file=sys.stderr)
    if blocking(problems):
        return 1
    notes = []
    prepare(settings, log=lambda line: notes.append(line) if line.startswith('Frame rate') else None)
    process, log = launch(settings, seconds, header=notes)
    print(f'Rodando (log: {log})', flush=True)
    tail = logtail.LogTail(log)
    while True:   # echo only: the game never waits for this loop or the console
        done = process.poll() is not None
        try:
            for line in tail.poll(final=done):
                print(line, flush=True)
        except (OSError, ValueError):
            pass
        if done:
            return process.returncode
        time.sleep(0.2)


if __name__ == '__main__':
    sys.exit(main())
