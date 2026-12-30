#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Last Guardian launcher (Tkinter, Linux and Windows), in English plus language packs.

Game folder, game and interface language, display, FPS overlay, VRAM budget and sound;
Play starts the game through tlg_run.py (the same code path as run_tlg.sh) and shows its log.
Settings live in ~/.config/tlg-launcher/settings.json (%APPDATA% on Windows).
"""
import atexit
import locale
import os
import re
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk
import tkinter.font as tkfont

sys.path.insert(0, str(Path(__file__).resolve().parent))
# Started as a script this module is __main__; without this alias `import tlg_launcher` (langpack)
# would load a second copy, and the language pack would change that copy's TEXT, not the one shown.
sys.modules.setdefault('tlg_launcher', sys.modules[__name__])
import backports_table  # noqa: E402
import game_image  # noqa: E402
import input_method  # noqa: E402
import langpack  # noqa: E402
import logtail  # noqa: E402
import pad_page  # noqa: E402
import preset_share  # noqa: E402
import tlg_run  # noqa: E402
import trophy_key  # noqa: E402
import update_check  # noqa: E402
import savemanager  # noqa: E402,F401  (puts scripts/ on sys.path)
import soundtrack  # noqa: E402
import practice_save  # noqa: E402
import start_points  # noqa: E402

# Colors: warm dark with one gold accent (the home screen fades the art into BG).
BG, PANEL, FIELD, LINE = '#16140f', '#201d17', '#0f0e0b', '#3a352b'
TEXT_COLOR, MUTED, DIM, ACCENT = '#efe9dd', '#a9a394', '#8a8476', '#e2b878'
WARN = '#e8604c'  # red: a status line the player should act on
SERIF = 'Georgia' if sys.platform == 'win32' else 'serif'
HOME_SIZE = (1100, 620)
BACKGROUND_NAMES = ('launcher_background.png', 'launcher_background.jpg')

# The port's name stays English in every language pack, like a brand name.
EDITION = 'The Definitive Edition'
TITLE = f'The Last Guardian — {EDITION}'

TEXT = {
    'home_settings': 'Settings',
    'home_graphics': 'Graphics',
    'home_advanced': 'Advanced',
    'home_controller': 'Controller',
    'home_keys': 'Keys & mouse',
    'home_mods': 'Extras',
    'home_video': 'Video',
    'home_controls': 'Controls',
    'mouse_section': 'Mouse',
    'memory': 'Video memory',
    'display': 'Display',
    'launcher_section': 'Launcher',
    'scene_section': 'Display, shadows and textures',
    'home_logs': 'Debug',
    'tab_log': 'Log',
    'tab_bench': 'Benchmark',
    'tab_flags': 'Flags',
    'flags_warning': ('For bug reports only. Change these only when you are asked to in an issue on GitHub. '
                      'A wrong setting can make the game slower or crash it. "Restore defaults" puts everything back. '
                      'Changes apply the next time the game starts; the log lists every switch you changed.'),
    'flags_restore': 'Restore defaults',
    'flags_logging': 'Logging',
    'flags_crash': 'Crash tests',
    'flags_memory': 'Memory tests',
    'log_gpu': 'GPU messages',
    'log_gpu_hint': 'The graphics emulation also logs its info messages, not only warnings.',
    'log_vk_fault': 'GPU crash report',
    'log_vk_fault_hint': 'When the graphics card gives up (device lost), the log says which draw and which address faulted. Needs driver support.',
    'log_writes': 'Game memory writes',
    'log_writes_hint': 'Keeps the latest GPU writes to game memory, for a crash report.',
    'log_page_history': 'Page history',
    'log_page_history_hint': 'Keeps the latest memory page tracking changes, for a fault loop report.',
    'log_perf_diag': 'GPU wait report',
    'log_perf_diag_hint': 'Logs where the game waits for the graphics card.',
    'log_stop_report': 'Slow frame report',
    'log_stop_report_hint': 'When a frame takes longer than 250 ms, logs what every thread is doing.',
    'flag_hdr_hint_rule': 'HDR hint box rule',
    'flag_hdr_hint_rule_hint': 'Since v0.9.2: places the 21:9 HDR hint boxes. Test switch (issues #68, #78): turn it off to check whether a crash at start comes from it.',
    'flag_bind_guard': 'Bind guard',
    'flag_bind_guard_hint': 'Fix for a crash while loading. Test switch: off is the behaviour without the fix.',
    'flag_reinit_lock': 'Re-init lock',
    'flag_reinit_lock_hint': 'Fix for the load crash in issue #19. Test switch: off is the behaviour without the fix.',
    'flag_fault_nodrain': 'Fault no-drain',
    'flag_fault_nodrain_hint': 'Test switch from issue #38: handles some memory faults without waiting for the graphics card. Off by default.',
    'flag_pipeline_binaries': 'Pipeline binaries',
    'flag_pipeline_binaries_hint': 'Stores compiled shaders in the driver format. Off by default: it crashes on NVIDIA driver 595.',
    'flag_object_motion': 'Object motion',
    'flag_object_motion_hint': 'Experimental: per-object motion for DLSS and FSR, less smear on the boy and Trico. Costs about 10% FPS and may crash on AMD cards on Linux. Off by default.',
    'flag_granule': 'Group buffer memory',
    'flag_granule_hint': "Fix for issue #79: takes buffer memory from the graphics driver in larger pieces instead of many small ones. Older AMD cards on Windows can crash with \"out of memory\" without it. On by default.",
    'flags_game': 'Experimental game fixes',
    'game_trophy_test': 'Trophy test',
    'game_trophy_test_hint': 'Test only: 20 seconds after the start the next trophy unlocks, so you can see the pop-up and the Trophies tab in the menu. Test unlocks go to trophies_test.txt, not into your real trophy list. Off by default.',
    'trophies_section': 'Trophies',
    'trophy_key': 'PS4 trophy key',
    'trophy_key_save': 'Use key',
    'trophy_key_paste': 'Paste',
    'trophy_popup': 'Pop-up and sound on unlock',
    'trophy_popup_note': 'Trophy names need the trophy key. Without it the pop-up only shows a number.',
    'trophy_key_ok': 'Key works: {names} trophy names found. Saved.',
    'trophy_key_wrong': 'This key does not open the trophy file. Not saved.',
    'trophy_key_format': 'A key is 32 hex digits (0-9, A-F). Not saved.',
    'trophy_key_nofile': 'Saved, but not checked: no trophy file in the game folder.',
    'trophy_key_cleared': 'Key removed: the trophies are numbered.',
    'trophy_key_hint': 'Optional: the PS4 trophy key (32 hex digits) shows the trophy names. The port does not include it. Also in the in-game menu (Trophies tab).',
    'game_tail_climb': "Trico's tail climbing fix",
    'game_tail_climb_hint': "Experimental: the boy should no longer climb in place on Trico's moving tail. Changes the game's climbing code, so it works on every graphics card. Not fully tested: letting go, shake-offs, ropes and chains may behave differently. By @YsraEstudos. On by default.",
    'flags_rdna': 'RDNA2: possible improvements',
    'flags_deck': 'Steam Deck',
    'deck_job_sleep': 'Workers sleep while blocked',
    'deck_job_sleep_hint': ("The game's worker threads sleep instead of spinning while they wait for each other. "
                            'On the Steam Deck the processor and the graphics share one power budget, so the '
                            'graphics get more: about 14% more FPS on average there, most in fights. On a desktop PC '
                            'it costs FPS. The Steam Deck entries in the graphics presets turn it on, together with '
                            'Trico attachment order.'),
    'deck_sr2_edge': 'Trico attachment order',
    'deck_sr2_edge_hint': ("By @thearturord, thanks! Makes Trico's attachment step wait until the game has reset its "
                           'item table, so the sleeping workers cannot change the order. Use it together with '
                           "'Workers sleep while blocked'."),
    'rdna_memory_priority': 'Memory priority',
    'rdna_memory_priority_hint': 'Tells the graphics driver which memory matters most, so it stays on the card. May help older AMD cards (RDNA2, such as RX 6000). No gain measured on newer cards. By @YsraEstudos. Off by default.',
    'rdna_wave64': 'Wave64 shader stages',
    'rdna_wave64_hint': 'Runs more shader stages in the AMD wave64 mode. May help RDNA2 cards (RX 6000). On RX 9000 and RTX no gain, sometimes a few percent slower. By @YsraEstudos. Off by default.',
    'rdna_sem_spin': 'Short spin-wait',
    'rdna_sem_spin_hint': 'Waits a moment actively before the game thread sleeps, for faster wake-ups. May help RDNA2 systems. Within noise on our test PCs. By @YsraEstudos. Off by default.',
    'rdna_submit_draws': 'Early draw submit',
    'rdna_submit_draws_hint': 'Sends work to the graphics card after every 1024 draws instead of once per frame. AMD cards only. May help RDNA2 cards. By @YsraEstudos. Off by default.',
    'flag_sema_fast': 'Faster game thread signals',
    'flag_sema_fast_hint': "Fix for issue #41: the game's threads wait less for each other, a few percent more FPS, most on slower CPUs. On by default.",
    'flag_vk_validation': 'Vulkan validation',
    'flag_vk_validation_hint': 'Checks every graphics call. Very slow, and only works with the Vulkan SDK installed. For developers.',
    'home_soundtrack': 'Soundtrack',
    'soundtrack_hint': ("All the game's music, read from your own game folder. The game has no track titles: each piece is "
                        "named by the stage it plays in, with the game's own working name where it has one. The music is "
                        "mixed in surround: pick Stereo for two speakers or headphones, 5.1 surround for a surround set."),
    'soundtrack_piece': 'Piece {n}',
    'soundtrack_fight': 'Soldier fight, layer {n}',
    'soundtrack_length': 'Length',
    'soundtrack_play': 'Play',
    'soundtrack_pause': 'Pause',
    'soundtrack_next': 'Next',
    'soundtrack_stop': 'Stop',
    'soundtrack_volume': 'Volume',
    'soundtrack_speakers': 'Speakers',
    'soundtrack_stereo': 'Stereo',
    'soundtrack_surround': '5.1 surround',
    'soundtrack_loading': 'Reading the music from the game folder…',
    'soundtrack_count': '{count} pieces, {minutes} minutes',
    'soundtrack_none': 'No music found. Set the game folder in Settings first.',
    'soundtrack_failed': 'This piece could not be played.',
    'home_start': 'Start at…',
    'start_title': 'Start at a point',
    'start_hint': "Starts the game at the chosen start point: it continues your save, then jumps there.\n\nYour saves are copied before the game starts and put back when it closes, so nothing from this run is kept. If the launcher or the PC stops first, the next launcher start puts them back.",
    'start_stage': 'Stage',
    'start_point': 'Start point',
    'start_go': 'Start here',
    'start_note': 'Practice run: your saves are put back when the game closes. Use Play for normal play.',
    'start_no_save': 'Needs a save to continue from. Play normally until the game has saved once, then come back.',
    'start_starting': 'Practice start at {point}: saves copied.',
    'start_restored': 'Your saves from before the practice start are back.',
    'start_restore_failed': ('Could not put your saves back yet ({error}). They are safe in {path}; the '
                             'launcher tries again at its next start.'),
    'home_quit': 'Quit',
    'home_back': '‹  Back',
    'home_picture': 'Background picture…',
    'home_picture_reset': 'Default picture',
    'home_cache': 'Clear shader cache',
    'copy_command_tip': ('Copies the command that starts the game with the current settings, without this '
                         'launcher (for use in, for instance, Steam: Add a Non-Steam Game).'),
    'copy_command': 'Start command copied: paste it in Steam (Add a Non-Steam Game > Properties > Target).',
    'home_music_on': '♪ Music on',
    'home_music_off': '♪ Music off',
    'home_running': 'Running',
    'game': 'Game',
    'game_dir': 'Game folder',
    'browse': 'Browse…',
    'browse_zar': '.zar…',
    'browse_zar_tip': ('Pick a packed game file (.zar) instead of a folder. The game unpacks data while '
                       'it plays, which costs some CPU: loads can take a bit longer and streaming '
                       'may hitch on slower CPUs. A plain folder is fastest.'),
    'pack_zar': 'Pack…',
    'pack_zar_tip': ('Packs the game folder into one compressed .zar file that the port reads directly '
                     '(saves disk space). The folder is kept; delete it yourself after a test start. '
                     'Playing from a .zar uses some extra CPU (slightly longer loads, possible '
                     'hitches on slower CPUs).'),
    'pack_zar_need_folder': 'Pick the game folder first (a folder, not a .zar).',
    'pack_zar_running': 'Packing the game: {line}',
    'pack_zar_done': 'Packed into {path}. The game setting now points at the .zar.',
    'pack_zar_failed': 'Packing failed: {error}',
    'texpack_dir': 'Texture packs folder (empty = default)',
    'texture_pack': 'Texture pack',
    'texture_pack_off': 'Off (original textures)',
    'texture_pack_hint': ('Default: off. Packs are folders with an index.txt in the texture packs folder; '
                          'make one with ps4-texturepack-generator (docs/texture-pack.md). Takes effect at the next start '
                          '(switch live in the in-game menu, Image tab).'),
    'language': 'Language',
    'game_language': 'Game language (voice and text)',
    'ui_language': 'Launcher and menu language',
    'ui_language_hint': ('Language packs: port/docs/language-packs.md. A pack can leave texts out; those stay '
                         'English. The in-game menu follows at the next game start.'),
    'auto': 'Automatic (system)',
    'video': 'Video',
    'image': 'Image',
    'display_mode': 'Display mode',
    'Windowed': 'Windowed',
    'Borderless': 'Borderless window',
    'Fullscreen': 'Fullscreen',
    'vsync': 'VSync',
    'gpu': 'Graphics card',
    'renderer': 'Renderer',
    'renderer_default': 'Classic Engine (maintenance mode)',
    'renderer_vulkan': 'Arico Engine (new)',
    'arico_notice_title': 'Arico Engine',
    'arico_notice': ('The game now starts with the Arico Engine, a new renderer. Your other settings stay as they were.\n\n'
                     'If something looks wrong or runs badly, you can switch back at any time: {video} page, '
                     '{renderer}: {default}. Please report the problem with the log, so it can be fixed.'),
    'renderer_hint': ('Classic Engine (maintenance mode): the renderer with every graphics option, which replays the PS4\'s '
                      'graphics work on your graphics card. It still gets fixes, but no new features.\n\nArico Engine (the default): a new engine that draws straight '
                      'from the game\'s own render calls with its own Vulkan code, so the PS4 graphics work is never '
                      'made and replayed, which saves processor work. It has DLAA, FSR 3.1, FSR 4, '
                      'TAA and XeSS, frame generation, ambient occlusion and shadow timing. Not yet: HDR, sharpening, '
                      'texture packs, shadow resolution, LOD bias, anisotropic filtering and the memory switches '
                      '(greyed out). Restart the game to switch. The Steam Deck entries in the preset list pick it.\n\n'
                      'The Arico Engine is the work of @thearturord. A great deal of effort went into it, with great '
                      'results.'),
    'renderer_disabled': 'disabled',
    'gpu_auto': 'Automatic (most video memory)',
    'monitor': 'Monitor',
    'monitor_main': 'Main display',
    'monitor_main_tag': 'main',
    'monitor_missing': '{name} (not connected)',
    'monitor_hint': ('Which monitor the game opens on: a window is centred on it, Borderless and '
                     'Fullscreen fill it. Main display is the one the system marks as main. If the '
                     'chosen monitor is not connected, the game opens on the main display.'),
    'gpu_hint': ('Which graphics card runs the game. On a PC with two cards, '
                 'pick the integrated one to test a weak-GPU problem. Automatic takes the card with the most video memory.'),
    'frame_rate': 'Frame rate (experimental)',
    'resolution': 'Resolution',
    'resolution_hint': 'Rendered natively; wider than 16:9 shows more of the scene and moves the HUD out to the edges',
    'fps_30': '30 FPS (as on PS4)',
    'deck_preset_fsr4': 'Steam Deck FSR 4 (Arico Engine)',
    'fps_60': '60 FPS',
    'fps_120': '120 FPS',
    'fps_unlocked': 'Unlocked (up to the display)',
    'fps_unlocked_warning': 'Warning: Unlocked breaks certain scenes. Only for testing and benchmarking.',
    'fps_hint': ('60/unlocked patch eboot 1.03 in memory. Unlocked lowers the base frame rate by about '
                 '10 FPS against 60 at the same spot; pick 60 unless your PC runs well above 60'),
    'skip_logos': 'Skip the boot logos',
    'auto_continue': 'Auto continue (skip the title screen, load the last save)',
    'horns_built': 'The horn models are built on this PC.',
    'horns_failed': 'Could not build the horn models: {error}',
    'foxtail_built': 'The foxtail model is built on this PC.',
    'foxtail_failed': 'Could not build the foxtail model: {error}',
    'update_check': 'Check for new releases at start',
    'update_available': 'New release {tag} is out: click to see what is new and install it',
    'update_how': 'To update, unpack it over this folder: your saves and settings are kept.',
    'whatsnew_title': "What's new",
    'whatsnew_loading': 'Getting the release notes from GitHub…',
    'whatsnew_offline': 'Could not get the release notes (offline or GitHub busy). The download page has them.',
    'whatsnew_none': 'You have {version}: there is no newer release.',
    'whatsnew_since': 'You have {version}. New since then ({count} releases, newest first):',
    'update_install': 'Install {tag}',
    'update_download_page': 'Download page',
    'update_keeps': 'Install downloads the new version, checks it, puts it over this folder and starts the '
                    'launcher again. Your saves and settings are kept.',
    'update_confirm': 'Install {tag} now?\n\nThe launcher downloads it, checks it and replaces its program '
                      'files, then starts again. Your saves and settings are kept. The replaced files go to '
                      'the update/backup folder.',
    'update_downloading': 'Downloading: {done} of {total} MB…',
    'update_step_verify': 'Checking the download…',
    'update_step_extract': 'Unpacking…',
    'update_step_apply': 'Installing…',
    'update_done': '{tag} is installed. The launcher starts again…',
    'update_restart_by_hand': 'The update is installed, but the launcher could not start again ({error}). '
                              'Please start it yourself.',
    'update_close_running': 'The update is still downloading. Stop it?',
    'update_manual': 'This update needs a fresh download, so Install is off: get it from the download page '
                     'and follow its notes.',
    'update_err_source':'Install works only in a release download.',
    'update_err_no_write': 'The launcher may not write to this folder.',
    'update_err_no_package': 'Release {tag} has no download for this system yet.',
    'update_err_game_running': 'Close the game first, then install.',
    'update_err_download': 'The download failed: {error}',
    'update_err_checksum': 'The download does not match its checksum, so nothing was installed. Try again.',
    'update_err_package': 'The download is not a valid package ({error}), so nothing was installed.',
    'update_err_space': 'Not enough free disk space: about {need} is needed.',
    'update_err_swap': 'Installing failed at {path} ({error}). The old version was put back.',
    'update_err_cancelled': 'Stopped. Nothing was installed.',
    'old_version': 'Game version {version}: install update 01.03, the game does not start without it',
    'game_code': 'eboot.bin is not the game code of update 01.03: the game does not start. Install update 01.03 (see the README)',
    'fps_unsupported': 'eboot.bin was changed by another patch or cheat: 60 FPS and Unlocked do not work, the game runs at 30 FPS (see the README)',
    'untested_disc': 'Untested game version ({serial}): it may not work fully. Please share your log if something goes wrong',
    'debug': 'Debug (at start)',
    'bench_title': 'Benchmark',
    'bench_text': ('Measures how fast the game runs on this PC, scene by scene, all by itself: each scene is '
                   'loaded from a clean save, the camera stands still, and the frame rate of every second is '
                   'recorded. Your own saves are set aside first and put back afterwards.\n\n'
                   'Hands off while it runs: the game opens full screen for every scene, about a minute each. '
                   'The result is a single .zip report file — attach it to a GitHub issue so the developers can '
                   'see exactly how each scene runs on your PC.'),
    'bench_full': 'All scenes ({count})',
    'bench_pick': 'Pick scenes from the list',
    'bench_custom': 'Custom list (paste)',
    'bench_custom_hint': ('One scene per line, as stage:start point. The list to run usually comes from a '
                          'developer on GitHub; the lines below are examples.'),
    'bench_seconds': 'Seconds measured per scene',
    'bench_estimate': 'Estimated time: about {minutes} min for {count} scenes',
    'bench_pilot': 'Let Trico drive (Tricopilot)',
    'bench_pilot_help': ("Every scene is measured with Trico walking around instead of standing still, so the "
        "numbers include his animation, his physics and the camera following him. Tricopilot is the "
        "developers' own debug tool, still in the game: they left the game running by itself for "
        "hours with it. Keep it off to compare with other people's runs, and say it was on when you "
        "share a run with it (the report notes it too)."),
    'bench_pilot_cam': 'Camera',
    'bench_cam_near': 'Near',
    'bench_cam_middle': 'Middle',
    'bench_cam_far': 'Far',
    'bench_cam_game': 'Game camera',
    'bench_pilot_cam_help': ("Which camera watches Trico while he drives. Near keeps him big in the picture and is the "
        "best of the four in open scenes. Middle is the one the developers' tool picks itself: a "
        "classic top-down view, but in a narrow or roofed place the camera can end up inside the "
        "rock. Far looks down on the whole area, lovely in a valley and useless indoors, because "
        "Trico becomes a dot. Game camera leaves the normal camera alone, so it keeps following the "
        "boy while Trico wanders off. It only changes what you see, not what is measured."),
    'bench_start': 'Start',
    'bench_stop': 'Stop',
    'bench_open_folder': 'Open the report folder',
    'bench_running': 'Scene {index} of {total}: {point}',
    'bench_done': 'Done. Report: {name}',
    'bench_stopped': 'Stopped. A partial report was still written.',
    'bench_bad_points': 'Not in the scene list: {points}',
    'bench_no_points': 'The custom list is empty.',
    'bench_game_running': 'Close the game first.',
    'bench_busy': 'A benchmark is running.',
    'level_select': 'Level select and QA menu',
    'debug_logging': 'Advanced logging (for bug reports)',
    'debug_logging_hint': ('Can cost some FPS and makes the log bigger. Turn it on, make the problem happen, close the game, '
                           'send the newest file from the Logs folder, then turn it off again.'),
    'debug_hint': ('Level select: hold L1 while the title menu closes (Continue/New Game). QA menu: in game, hold L1 and press L3. '
                   'GoldHEN patches by illusionyy and DanielSvoboda.'),
    'show_fps': 'Show FPS overlay at start (F10 toggles)',
    'vram': 'Texture cache budget (MB of VRAM)',
    'vram_hint': ('7000 suits every card with 8 GB or more: keep it there, also on a big card. A low budget throws textures away all the time; higher is not faster: the cache is only cleaned when it gets full, '
                  'so a high budget lets old textures pile up and slows the game down over a long session. '
                  'Only lower it if your card has less than 8 GB of VRAM (6 GB: 5600, 4 GB: 3700). This is video card memory (VRAM), not RAM.'),
    'texture_cleanup': 'Clean up textures after each load',
    'arena_release': 'Debug: give back freed buffer memory',
    'arena_release_hint': 'Since v0.5.2: when the game frees memory, its graphics card copy goes too. Test switch (issue #38): turn it off to check whether a problem started with v0.5.2. Off is the behaviour before v0.5.2. From the Shadow of the Colossus PC port (@AjncSystem, @Oussama268). Also in the in-game menu (Insert → Performance).',
    'gc_live_budget': 'Debug: texture cleanup follows the driver',
    'gc_live_budget_hint': 'Since v0.5.2: texture cleanup starts at the video memory the driver offers now, never below the start-up limits. Test switch (issue #38): off uses only the start-up limits (the behaviour before v0.5.2), so textures are cleaned up sooner. Also in the in-game menu (Insert → Performance).',
    'keep_gpu_textures': 'Keep GPU-only textures',
    'keep_gpu_textures_hint': 'Keeps a texture the GPU drew into while its only correct copy is on the GPU (a game write right next to it blocks the copy back), until video memory is almost full. Without it, cleanup can throw that picture away and the game gets old data back. From SpartanPort (@maze1377). On by default; turn it off if video memory runs full more often. Also in the in-game menu (Insert → Performance).',
    'texture_cleanup_hint': ('Frees the textures of earlier stages all at once after each stage or checkpoint load. Not needed any more: since the texture cache '
                             'cleanup was fixed (issue #104), old textures no longer pile up. It can cause a short stutter after a load, '
                             'so it is off by default. Also in the in-game menu (Insert → Performance).'),
    'filters': 'Image filters (live in the in-game menu too, Insert → Image)',
    'aa_off': 'Off',
    'upscaler': 'Upscale method',
    'up_off': 'Built-in (game)',
    'up_dlss': 'DLSS (NVIDIA RTX)',
    'up_fsr3': 'FSR 3.1 (any card)',
    'up_fsr4': 'FSR 4 (any recent card)',
    'up_taa': 'TAA (any card)',
    'up_xess': 'XeSS (Intel, Windows)',
    'aa': 'Anti-aliasing',
    'aa_game': "Game's own (SMAA)",
    'aa_dlaa': 'DLAA (NVIDIA RTX)',
    'aa_xess': 'XeSS Native AA (Windows)',
    'aa_hint': "Smooths jagged edges. Yours to choose with Upscale method Off; an upscaler does its own. DLAA (NVIDIA RTX cards) and FSR 4 (any recent card) are the sharpest, XeSS Native AA (any recent card, Windows only) is close, FSR 3.1 runs on any card, TAA is lighter and softer. Game's own keeps only the game's SMAA, Off smooths nothing.",
    'upscaler_hint': "How the image gets its size. Off: drawn at the screen's size. Built-in, DLSS, FSR 3.1, FSR 4 and XeSS: drawn smaller and enlarged, for more speed; DLSS needs an NVIDIA RTX card, FSR 4 any recent card (not only AMD; sharper and steadier than FSR 3.1), XeSS any recent card on Windows (best on Intel Arc), FSR 3.1 runs on any card, Built-in is the game's own upscale pass. An upscaler also smooths the edges itself. F8 switches between Built-in and your choice in game.",
    'quality': 'Upscale quality',
    'preset_native': 'Off',
    'preset_quality': 'Quality',
    'preset_balanced': 'Balanced',
    'preset_performance': 'Performance',
    'preset_ultra': 'Ultra Performance',
    'quality_hint': ('How large the game draws each frame before the upscaler brings it to your resolution, per side: '
                     'Quality 67%, Balanced 59%, Performance 50%, Ultra Performance 33%. Lower is faster but less sharp. '
                     'Applied at start: the game restarts for a change.'),
    'fg_mode': 'Frame generation',
    'fg_hint': ('One made-up image between two game frames: smoother, a little more input delay. DLSS needs NVIDIA RTX 40 or newer; '
                "FSR is not tied to one brand. Not at 30 FPS. With VSync on, the screen's refresh rate must be at least twice "
                "the game's frame rate."),
    'fg_blocked': 'Off: the game runs at 30 FPS (frame rate or frame rate limit), too low for frame generation. Your choice comes back at a higher frame rate.',
    'aa_no_dlss': 'No DLSS on this GPU: it runs as FSR 3.1',
    'aa_no_fsr4': 'This GPU cannot run FSR 4: it runs as FSR 3.1',
    'aa_no_xess': 'XeSS is not available here (Windows only, needs libxess.dll): it runs as FSR 3.1',
    'sharpening': 'Sharpening',
    'sharpening_hint': ('Sharpens the image. With DLSS, FSR or TAA it is their own sharpening (scene only); with '
                        "Built-in it is AMD CAS on the final picture. Up to 100% the upscaler's own sharpening; "
                        'every 100% above adds one more pass (CAS stops at 100%). Default 175%.'),
    'sharpening_enable': 'Enable sharpening',
    'sharpening_disable': 'Disable sharpening',
    'color_adjust': 'Color adjustments',
    'color_brightness': 'Brightness (0 = unchanged)',
    'color_contrast': 'Contrast (1 = unchanged)',
    'color_saturation': 'Saturation (1 = unchanged)',
    'color_gamma': 'Gamma (1 = unchanged)',
    'audio': 'Audio',
    'audio_mute': 'Mute game sound',
    'audio_device': 'Output device',
    'audio_default': 'System default',
    'audio_surround': 'Always send 7.1 (for Windows Sonic / Dolby Atmos headphones)',
    'audio_hint': ('Applies at the next start. The list fills after the game ran once; an unplugged '
                   'device falls back to the system default.'),
    'controls': 'Controls',
    'menu_confirm': 'Menu confirm button (next launch)',
    'mouse_enabled': 'Mouse turns the camera',
    'mouse_invert_y': 'Invert mouse Y axis',
    'mouse_sensitivity': 'Mouse sensitivity',
    'mouse_hint': 'Esc releases the mouse; a click in the game window takes it back.',
    'remap': 'Keyboard and mouse buttons…',
    'remap_title': 'Keyboard and mouse buttons',
    'remap_help': ('Click Set and press a key or mouse button, or type SDL names (Space, Left Shift, '
                   'Mouse Left, Mouse X1, Wheel Up…). "|" gives several: Q|Mouse Left. "none": no key. '
                   'Empty: the default (grey). Applies at the next start.'),
    'button': 'PS4 button',
    'keys': 'Keys / mouse',
    'default': 'Default',
    'set': 'Set',
    'press': 'Press a key…',
    'reset': 'Reset all',
    'textures': 'Textures',
    'lod_bias': 'Texture LOD bias (DLAA)',
    'lod_bias_hint': ("Sharper (below 0) or softer (above 0) scene textures under DLAA; no effect without DLAA. "
                      "-1.00 is NVIDIA's advice for native resolution. Lower brings out fine detail, mostly on "
                      'grass (-3.00 has 31% more fine detail than +1.00), but can shimmer in motion.'),
    'aniso': 'Anisotropic filtering',
    'aniso_game': 'Game',
    'aniso_hint': ('Keeps ground and wall textures sharp at shallow angles. The game uses trilinear and 4x. In our '
                   'tests (a stone path, a pillar hall) 16x looked the same as Game; it stays on because the cost '
                   'is very small.'),
    'texture_pack_dialog_hint': ("AI-upscaled versions of the game's textures, made from your own copy of the game "
                                 '(ps4-texturepack-generator, docs/texture-pack.md); the game files are not changed. In game it '
                                 'switches live; textures appear as they load (a second or two).'),
    'texbuild_button': 'Build a texture pack… (experimental)',
    'texbuild_title': 'Build a texture pack (experimental)',
    'texbuild_experimental': ('EXPERIMENTAL: this is new. It can fail, take far longer than expected, or change in a '
                              'later version.'),
    'texbuild_text': ("Makes an AI-upscaled texture pack from your own copy of the game, on your own PC; the game "
                      'files are not changed. For now it upscales EVERY texture (FULL). A lighter build that only '
                      'upscales the textures that need it is coming, and will be the advised way.'),
    'texbuild_full': 'FULL: upscale everything',
    'texbuild_light': 'Light: advised (coming later)',
    'texbuild_gpu': 'Runs on',
    'texbuild_gpu_nvidia': 'Nvidia graphics card (RTX 20 or newer)',
    'texbuild_gpu_amd_windows': 'AMD or Intel graphics card (DirectML, experimental)',
    'texbuild_gpu_amd_linux': 'AMD graphics card (ROCm, experimental)',
    'texbuild_gpu_cpu': 'Processor only (takes days)',
    'texbuild_detecting': 'Looking for your graphics card…',
    'texbuild_found_nvidia': 'Found an Nvidia RTX card.',
    'texbuild_found_nvidia_old': ('This Nvidia card is older than RTX 20: the Nvidia kit does not run on it. Pick '
                                  '"Processor only", or try anyway?'),
    'texbuild_found_amd': 'Found an AMD card. AMD is experimental and untested so far.',
    'texbuild_found_none': 'No Nvidia card found. Check the choice above.',
    'texbuild_name': 'Pack name',
    'texbuild_warnings': ('Before you start:\n'
                          '• Disk: needs about {peak} GB free in the texture packs folder while it builds; about '
                          '{pack} GB stays when it is done.\n'
                          '• Download: a ready-made tool kit (Python, PyTorch, texconv; a few GB) and the upscale '
                          'model (64 MB, by Kim2091, CC BY-NC-SA 4.0: not for commercial use). Nothing is installed.\n'
                          '• Time: about 3 hours on an RTX 5090. Slower cards take longer, AMD is untested, '
                          'processor only takes days. You can stop and continue later.\n'
                          '• While it builds: the graphics card runs at full load and it uses a lot of system '
                          'memory (tested with 32 GB). Do not play at the same time.\n'
                          '• While you play: the pack only uses video memory the game leaves free, and gives it '
                          'back when the game needs it. With 8 GB of video memory or less, integrated graphics or '
                          'a Steam Deck, you may see few upscaled textures.'),
    'texbuild_free': 'Free now: {free} GB in {folder}',
    'texbuild_start': 'Start',
    'texbuild_stop': 'Stop',
    'texbuild_open_log': 'Open log',
    'texbuild_fetching': 'Getting the kit list…',
    'texbuild_ready': 'Not started.',
    'texbuild_downloading': 'Downloading {what}: {percent}%',
    'texbuild_unpacking': 'Unpacking the kit…',
    'texbuild_scanning': 'Listing the textures…',
    'texbuild_upscale': 'Upscaling: {done} of {total} textures',
    'texbuild_encode': 'Compressing: {done} of {total} textures',
    'texbuild_done': 'Done: pack "{name}" is picked. Start the game to see it.',
    'texbuild_failed': 'Stopped with an error; see the log: {log}',
    'texbuild_error': 'Could not go on: {error}',
    'texbuild_stopped': 'Stopped. Start again to continue where it stopped.',
    'texbuild_no_game': 'Set the game folder first (Settings).',
    'texbuild_zar': 'This needs the game as a folder; a packed game (.zar) cannot be read for this yet.',
    'texbuild_bad_name': 'Use a name of letters, digits, spaces, - _ or . (up to 60).',
    'texbuild_exists': 'A finished pack "{name}" is already there. Pick another name, or delete that folder first.',
    'texbuild_low_space': ('Not enough free space: about {need} GB is needed, {free} GB is free in {folder}. '
                           'The build will stop when the disk is full. Start anyway?'),
    'texbuild_confirm': ('Start the FULL build? It downloads about {kit} GB now (0 if the kit is already here), then '
                         'needs up to {peak} GB in {folder} and runs for hours.'),
    'texbuild_close_running': 'The build is running. Stop it? It continues where it stopped when you start it again.',
    'close': 'Close',
    'mark_default': 'Default: {value}',
    'mark_default_button': 'Default',
    'mark_on': 'on',
    'mark_off': 'off',
    'play': 'Play',
    'saves': 'Saves folder',
    'logs': 'Logs folder',
    'report_issue': 'Report a problem on GitHub',
    'rep_unknown': 'unknown',
    'rep_yes': 'yes',
    'rep_no': 'no',
    'rep_row_version': 'Port version',
    'rep_row_game': 'Game',
    'rep_row_os': 'System',
    'rep_row_cpu': 'CPU',
    'rep_row_ram': 'RAM',
    'rep_row_gpu': 'GPU',
    'rep_row_driver': 'Driver',
    'rep_gpu_none': 'not detected (vulkaninfo missing or no Vulkan driver)',
    'rep_h_hw': 'Hardware and version',
    'rep_h_log': 'Log summary',
    'rep_h_known': 'Known problems for this GPU',
    'rep_no_log': 'No log attached.',
    'rep_footer': 'Report generated locally by the launcher; user names in paths were replaced by <user>.',
    'rep_attach_zip': 'The full report is long: please attach the .zip saved by the launcher to this issue.',
    'rep_fps': 'FPS: average {avg} (lowest {lo}, highest {hi}; {n} samples)',
    'rep_worst': 'Worst frame: {ms} ms',
    'rep_no_fps': 'FPS: no "Frame stats" lines in this log',
    'rep_no_events': 'No Fault:, STOP: or FREEZE: lines in this log.',
    'rep_issue_title': 'Problem report: {gpu}',
    'report_busy': 'Collecting the report…',
    'disc_check': 'Check game disc',
    'disc_check_busy': 'Checking the game files…',
    'disc_check_no_game': 'Pick the game folder first (Settings > Game folder).',
    'disc_check_done': 'Disc check saved as {file} in the logs folder. Send that file or the copied text to the developers.',
    'disc_check_copy': 'Copy',
    'disc_check_copied': 'Copied: paste it in your GitHub issue or message.',
    'disc_check_open': 'Open file',
    'report_done': 'Issue form opened in the browser. Attach {zip} from the logs folder (log with user names removed).',
    'clear_cache': 'Clear shader cache',
    'clear_cache_ask': ('This deletes the compiled shaders ({size}); the next start takes longer to load and '
                        'may stutter at first. Continue?'),
    'clear_cache_empty': 'The shader cache is already empty.',
    'clear_cache_done': 'Shader cache cleared: {size} freed.',
    'clear_cache_failed': ('{size} freed, but {count} file(s) could not be deleted (in use? Close the game '
                           'and try again).'),
    'mods': 'Extras…',
    'menu_note': ("Two menus in game. Insert: the port's graphics menu (every setting applies live). "
                  "Development menu (the game's own QA menu): turn on 'Level select and QA menu' under Debug, "
                  'then in game hold L1 and press L3 (keyboard: hold 1, press Z).'),
    'graphics': 'Graphics…',
    'graphics_title': 'Graphics',
    'advanced': 'Advanced…',
    'advanced_title': 'Advanced settings',
    'advanced_hint': ('GPU readbacks: how the game gets back what the GPU wrote. Keep the defaults unless a scene '
                      'breaks or you are testing. Changes apply at the next start (the readback batch at once). '
                      'Graphics presets never change these.'),
    'gpu_readbacks': 'GPU readback mode',
    'gpu_readbacks_hint': 'How strictly CPU reads of GPU-written memory wait for the GPU.',
    'gpu_readbacks_why': ('The game reads GPU compute results on the CPU: Relaxed can give it stale data, Off none '
                          'at all.'),
    'readbacks_2': 'Precise',
    'readbacks_1': 'Relaxed',
    'readbacks_0': 'Off',
    'readback_batch_hint': 'When the game reads GPU-written memory, also copy back the GPU-written data around it.',
    'graphics_tips': 'Tip: tweak while playing',
    'graphics_hint': ('Best set in game: the in-game graphics menu has these settings and more (filters, colour, '
                      'Lab), and every change shows right away on the scene you are looking at. Go somewhere '
                      'outdoors with Trico in view, open the menu and compare. Changes are saved for the next start. '
                      '100% is the game as shipped.'),
    'graphics_keys': ('Insert          open / close the graphics menu (Esc closes)\n'
                      'L2 + R3         controller: hold L2, press R3\n'
                      'Q / E, L1 / R1  previous / next tab\n'
                      'F8              switch your upscaler / Built-in\n'
                      'F10             show / hide the FPS counter'),
    'hdr_hint': "The game's own HDR10 output, used when HDR is on in Windows display settings.",
    'photo_hdr': 'Photo mode: also save an HDR picture',
    'photo_hdr_hint': ('With HDR on, every photo is saved twice: a normal picture that looks right everywhere, and an HDR picture '
                       '(name ending in -hdr.png) for HDR screens; Chrome and Edge show it in HDR. Off: only the normal picture. '
                       'With HDR off there is only the normal picture.'),
    'shadow_scale': 'Shadow resolution',
    'shadow_game': 'Medium (2048)',
    'shadow_low': 'Low (1024)',
    'shadow_high': 'High (4096)',
    'graphics_preset': 'Graphics preset',
    'graphics_preset_hint': ('All look settings and the texture pack at once. Stock is the game as shipped; '
                             'save your own here or in the in-game menu (Insert, Image tab). Older or '
                             'weaker PC: pick Low-end PC (Stock with shadows at 50% distance, Lite shadows and 1024 shadow maps; keeps your '
                             'resolution and FPS). Steam Deck: pick Steam Deck (experimental), Low-end PC '
                             'plus 1280x800, 30 FPS, no upscaling and frame generation off: tell us how it runs.'),
    'preset_save': 'Save as preset',
    'preset_save_button': 'Save',
    'preset_save_bad': 'Type a name (letters, digits, space, - or _; not Stock, Recommended, Low-end PC or Steam Deck).',
    'preset_stock': 'Stock (as shipped)',
    'preset_recommended': 'Recommended (default)',
    'preset_lowend': 'Low-end PC',
    'preset_custom': 'Custom',
    'shadow_hint': ("Draws the shadow maps at the game's 2048x2048 or at 2x that (default: Medium). "
                    'High looks slightly better, with a bit less shimmer of tree and leaf shadows, and uses up to about 0.5 GB of video memory. With 8 GB of video memory or less keep Medium: running out causes stutter and crashes.'),
    'grass_smooth': 'Grass animated every frame (default)',
    'grass_hint': ('The game moves most grass only every 4th frame, which looks choppy at high frame rates. '
                   'Off is as shipped.'),
    'shadow_lite': 'Lite shadows',
    'shadow_lite_hint': ("Leaves out the closest of the game's four shadow layers, as the game itself does in "
                         'some areas. A few % more FPS on older CPUs and the Steam Deck; shadows close to the '
                         'camera get a little softer. Off is as shipped.'),
    'shadow_stagger': 'Shadow timing: far shadows less often',
    'shadow_stagger_hint': ('Arico Engine only. Redraws the far shadow maps less often: the nearest every frame, the '
                            'next every 2nd frame, the far ones every 3rd. A few FPS more on the Steam Deck; far '
                            'shadows can trail moving objects by a frame. Off is as shipped.'),
    'effect_fog_distance': 'Fog distance',
    'effect_fog_distance_hint': ('Where the fog starts and reaches full strength. Default 100% is as shipped; lower '
                                 'brings the fog closer.'),
    'effect_shadow_distance': 'Shadow distance',
    'effect_shadow_distance_hint': ('How far away objects still get sharp shadows. Default 100% is as shipped. '
                                    '50% gives a few to 10% more FPS on older CPUs and the Steam Deck; far '
                                    'shadows get softer, near ones stay the same.'),
    'effect_haze_fringe':'Haze color fringe',
    'effect_haze_fringe_hint': ("The game's chromatic aberration on the light haze: yellow and blue edges around "
                                'objects against fog, strongest toward the screen edges. Sharp anti-aliasing (DLAA, '
                                'DLSS) makes it stand out more. Default 0% gives clean edges; 100% is as shipped.'),
    'effect_boy_wind': 'Boy wind (hair + clothing)',
    'effect_boy_wind_hint': ("How strongly the wind moves the boy's hair and clothing. Default 100% is as shipped and "
                             'can look like a storm; 50% is recommended, 30% is calm.'),
    'effect_tree_wind': 'Tree wind',
    'effect_tree_wind_hint': ('How strongly the wind moves trees, leaves and ivy. Default 100% is as shipped; 50% '
                              'looks more natural (recommended), 0% keeps them still.'),
    'effects': 'Game effects (100% = as shipped)',
    'effect_ssao': 'Ambient occlusion',
    'effect_ssao_hint': ('Strength of the contact shadows in corners and under grass. 0% turns the pass off (saves a '
                         'little GPU time). Above 150% the half-resolution AO shows blocky halos.'),
    'effect_bloom': 'Bloom',
    'effect_bloom_hint': 'Glow around bright light. 0% turns the pass off.',
    'effect_ssr': 'Screen-space reflections',
    'effect_ssr_hint': 'Reflections and light glare on water and wet stone. 0% turns the pass off.',
    'effect_motion_blur': 'Motion blur',
    'effect_motion_blur_hint': 'Camera motion blur. 0% turns the pass off.',
    'effect_vignette_add': 'Vignette',
    'effect_vignette_add_hint': 'Darkened screen corners. The game ships with this off: 0% is as shipped and recommended.',
    'effect_game_sharpen': 'Game sharpening',
    'effect_game_sharpen_hint': "The game's own sharpening filter. On by default: 100% is the original and the maximum (recommended).",
    'effect_fov': 'Field of view',
    'effect_fov_hint': 'Camera field of view. Default 70° is as shipped; higher shows more around the boy.',
    'effect_trico_feathers': 'Trico feather wind',
    'effect_trico_feathers_hint': "How strongly the wind moves Trico's feathers. Default 100% is as shipped; 0% keeps them still.",
    'mods_title': 'Extras',
    'mods_hint': ('Drop shadPS4/GoldHEN cheat XML files in the mods folder, then turn them on here. '
                  'Nothing here changes the game until you enable it.'),
    'mods_warning': 'A cheat can crash the game or behave oddly; if that happens, turn it off here.',
    'mods_folder': 'Open mods folder',
    'mods_refresh': 'Refresh list',
    'mods_empty': 'No cheat XML files found in the mods folder yet.',
    'quit': 'Quit',
    'ready': 'Ready to play.',
    'missing': 'Missing',
    'game_file_wrong': 'A game file is a different version than the game needs ({detail}). Copy sce_module/libc.prx from your own base game dump back into the game folder, then start again.',
    'not_built': 'Port not built (run build.sh)',
    'preparing': 'Preparing the game…',
    'running': 'Playing — log:',
    'ended': 'Game closed (exit code {code}).',
    'crashed': 'The game closed with an error (code {code}). The log has the details.',
    'crashed_memory': 'The game ran out of memory (code {code}). The log has the details.',
    'crashed_device': 'The graphics driver stopped responding (code {code}). The log has the details.',
    'crashed_game': 'The game stopped on an internal error (code {code}). The log has the details.',
    'already': 'The game is already running.',
    'error': 'Error',
}
GAME_LANGUAGE_NAMES = {'ja': tlg_run.JAPANESE_FALLBACK_LABEL,
                       'en': 'English', 'fr': 'Français', 'es_ES': 'Español (España)',
                       'de': 'Deutsch', 'it': 'Italiano', 'nl': 'Nederlands',
                       'pt_PT': 'Português (Portugal)', 'ru': 'Русский', 'fi': 'Suomi',
                       'sv': 'Svenska', 'da': 'Dansk', 'no': 'Norsk', 'pl': 'Polski',
                       'tr': 'Türkçe', 'ar': 'العربية',
                       'pt_BR': 'Português (Brasil)', 'es_LA': 'Español (Latinoamérica)',
                       'fr_CA': 'Français (Canada)', 'ko': '한국어', 'zh_TW': '繁體中文',
                       'zh_CN': '简体中文'}
DISPLAY_MODES = ['Windowed', 'Borderless', 'Fullscreen']


# The PS4 buttons the remap dialog lists, with what they do in The Last Guardian when known.
PS4_BUTTONS = [
    ('cross', 'Cross (X)', 'jump'), ('circle', 'Circle', None), ('square', 'Square', None),
    ('triangle', 'Triangle', 'grab, hold on'), ('l1', 'L1', None),
    ('r1', 'R1', 'call Trico'), ('l2', 'L2', None), ('r2', 'R2', None), ('l3', 'L3', None),
    ('r3', 'R3', None), ('options', 'Options', 'menu'),
    ('touchpad_left', 'Touchpad (left)', 'photo mode'),
    ('touchpad_right', 'Touchpad (right)', 'pause'),
    ('up', 'D-pad up', None), ('down', 'D-pad down', None), ('left', 'D-pad left', None), ('right', 'D-pad right', None),
    # Not buttons: the sticks and the motion sensor from the keyboard (issue #104).
    ('move_up', 'Left stick up', 'move forward'), ('move_down', 'Left stick down', 'move back'),
    ('move_left', 'Left stick left', 'move left'), ('move_right', 'Left stick right', 'move right'),
    ('camera_up', 'Right stick up', 'camera up'), ('camera_down', 'Right stick down', 'camera down'),
    ('camera_left', 'Right stick left', 'camera left'), ('camera_right', 'Right stick right', 'camera right'),
    ('tilt_right', 'Tilt controller right', None), ('tilt_left', 'Tilt controller left', None),
    ('shake', 'Shake controller', None),
    ('walk', 'Walk (hold)', 'move keys walk instead of run'),
]
# Tk key names -> SDL key names (src/runtime_pad.c reads SDL names); letters and digits are the same.
TK_TO_SDL = {
    'space': 'Space', 'Shift_L': 'Left Shift', 'Shift_R': 'Right Shift', 'Control_L': 'Left Ctrl',
    'Control_R': 'Right Ctrl', 'Alt_L': 'Left Alt', 'Alt_R': 'Right Alt', 'Return': 'Return', 'Tab': 'Tab',
    'BackSpace': 'Backspace', 'Up': 'Up', 'Down': 'Down', 'Left': 'Left', 'Right': 'Right', 'Delete': 'Delete',
    'Insert': 'Insert', 'Home': 'Home', 'End': 'End', 'Prior': 'PageUp', 'Next': 'PageDown',
    # The comma is "Comma": a bare ',' splits the key_map entries (issue #115).
    'Caps_Lock': 'CapsLock', 'comma': 'Comma', 'period': '.', 'minus': '-', 'equal': '=', 'slash': '/',
    'semicolon': ';', 'apostrophe': "'", 'bracketleft': '[', 'bracketright': ']', 'backslash': '\\',
    'grave': '`', 'KP_Enter': 'Keypad Enter',
    # The rest of the numpad (issue #115); with NumLock off Tk names the digits by their arrows.
    'KP_Add': 'Keypad +', 'KP_Subtract': 'Keypad -', 'KP_Multiply': 'Keypad *', 'KP_Divide': 'Keypad /',
    'KP_Decimal': 'Keypad .', 'KP_Delete': 'Keypad .', 'KP_Insert': 'Keypad 0', 'KP_End': 'Keypad 1',
    'KP_Down': 'Keypad 2', 'KP_Next': 'Keypad 3', 'KP_Left': 'Keypad 4', 'KP_Begin': 'Keypad 5',
    'KP_Right': 'Keypad 6', 'KP_Home': 'Keypad 7', 'KP_Up': 'Keypad 8', 'KP_Prior': 'Keypad 9',
}
# Windows key codes of the numpad: Tk there may name its keys as the main ones ('8', 'Up').
WIN_NUMPAD = {**{0x60 + n: f'Keypad {n}' for n in range(10)}, 0x6A: 'Keypad *', 0x6B: 'Keypad +',
              0x6D: 'Keypad -', 0x6E: 'Keypad .', 0x6F: 'Keypad /'}
TK_MOUSE = {1: 'Mouse Left', 2: 'Mouse Middle', 3: 'Mouse Right', 8: 'Mouse X1', 9: 'Mouse X2'}


def sdl_mouse_name(num, windowing, tk_version):
    """The SDL name of a Tk mouse button, or None. Tk numbers the extra buttons per system: Tk 8.6
    on Windows gives the side buttons as 4/5, X11 before Tk 9 gives the wheel as 4-7 (up, down,
    left, right) and the side buttons as 8/9; Tk 9 sends the wheel as <MouseWheel> everywhere."""
    if tk_version < 8.7 and windowing == 'win32' and num in (4, 5):
        return 'Mouse X1' if num == 4 else 'Mouse X2'
    if tk_version < 9.0 and windowing == 'x11' and num in (4, 5, 6, 7):
        return ('Wheel Up', 'Wheel Down', 'Wheel Left', 'Wheel Right')[num - 4]
    return TK_MOUSE.get(num)


def sdl_wheel_name(delta, horizontal):
    """The SDL name of a Tk <MouseWheel> turn (Shift: the sideways wheel; positive = up / left)."""
    if not delta:
        return None
    if horizontal:
        return 'Wheel Left' if delta > 0 else 'Wheel Right'
    return 'Wheel Up' if delta > 0 else 'Wheel Down'


def sdl_key_name(keysym, keycode=None):
    """The SDL name of a Tk key, or None (Esc releases the mouse in game; F-keys are the port's)."""
    if sys.platform == 'win32' and keycode in WIN_NUMPAD:
        return WIN_NUMPAD[keycode]
    if keysym in TK_TO_SDL:
        return TK_TO_SDL[keysym]
    if len(keysym) == 1 and keysym.isalnum():
        return keysym.upper()
    if keysym.startswith('KP_') and keysym[3:].isdigit():
        return f'Keypad {keysym[3:]}'
    return None

# Image filters: kept in tlg.ini only (the in-game menu writes the same keys), with their
# defaults and ranges (tlg_graphics.h).
INI_DEFAULTS = {'smaa': '0', 'sharpen': '1', 'sharpness': '1.75', 'color_adjust': '1', 'color_brightness': '0.00',
                'color_contrast': '1.00', 'color_saturation': '1.00', 'color_gamma': '1.00'}
# The Upscaler row (tlg.ini upscaler): (label, value). DLSS needs an NVIDIA RTX card, FSR 4 a
# recent card (the game checks both once per install and runs FSR 3.1 meanwhile); FSR 3.1 runs
# on any card; off is the game's own upscale pass. At Native AA quality the upscaler is the
# anti-aliasing, below it the upscaler is too (no separate AA checkbox; dlaa = not Built-in).
# TAA (2026-11-07): our own light temporal AA at native size, between SMAA and DLAA in cost.
# XeSS (issue #62): Intel's libxess.dll, Windows only; the game checks it as DLSS and FSR 4.
UPSCALERS = [('up_off', 'off'), ('up_dlss', 'dlss'), ('up_fsr3', 'fsr3'), ('up_fsr4', 'fsr4'), ('up_taa', 'taa'),
             ('up_xess', 'xess')]
# The Video page's three rows (as the in-game menu). Upscale method: Off or an upscaler
# (supersampling removed, user 2026-11-10); Upscale quality: the render size; Anti-aliasing: free
# to choose only with method Off (an upscaler is its own). Stored as before: tlg.ini preset (0 off,
# 1-4 upscaling) and upscaler (the upscaler, or the anti-aliasing).
METHODS = [('preset_native', None), ('up_off', 'off'), ('up_dlss', 'dlss'), ('up_fsr3', 'fsr3'), ('up_fsr4', 'fsr4'),
           ('up_xess', 'xess')]
METHOD_OFF = 0
# Off: no anti-aliasing at all ('none': tlg.ini upscaler off + game_smaa=0, the game's SMAA cleared
# too, user 2026-11-22); Game's own: upscaler off, the game's SMAA only.
AA_CHOICES = [('aa_off', 'none'), ('aa_game', 'off'), ('aa_dlaa', 'dlss'), ('up_fsr3', 'fsr3'), ('up_fsr4', 'fsr4'), ('up_taa', 'taa'),
              ('aa_xess', 'xess')]


def fg_mode_of(ini):
    value = ini.get('frame_generation', '0')
    return int(value) if value in ('1', '2') else 0


FG_NAMES = {1: 'DLSS', 2: 'FSR 3.1'}


def fg_blocked(settings, ini):
    """Frame generation is off at a 30 FPS game rate: the frame rate mode or the frame rate limit
    (the game's own rule, TlgSettings::FrameGenerationBlocked). tlg.ini keeps the choice."""
    return settings.get('frame_rate') == '30' or ini.get('fps_limit') == '30'


def fg_modes(ini):
    """The choices of the Frame generation row: no DLSS once the game found the card cannot do
    DLSS frame generation (dlss_fg_supported, written by the game)."""
    return [0, 2] if ini.get('dlss_fg_supported') == '0' else [0, 1, 2]


def fg_modes_for(settings, ini):
    """fg_modes for the renderer picked: the same choices with both, as the in-game menu (owner 12-26: the Arico
    Engine runs DLSS and FSR frame generation, tlg_run.backend_aa_env TLG_VKB_FG dlss / fsr)."""
    return fg_modes(ini)


def fg_shown(settings, ini):
    """The mode the row shows and the game runs: Off while blocked or without the card for it."""
    stored = fg_mode_of(ini)
    return 0 if fg_blocked(settings, ini) or stored not in fg_modes_for(settings, ini) else stored


def dlss_unsupported(ini):
    # The game writes its DLSS check (dlss_supported); without DLSS, DLAA runs as FSR 3.1.
    return ini.get('dlss_supported') == '0'


def fsr4_unsupported(ini):
    # The game writes its FSR 4 check (fsr4_supported); without it, FSR 4 runs as FSR 3.1.
    return ini.get('fsr4_supported') == '0'


def xess_unsupported(ini):
    # The game writes its XeSS check (xess_supported); XeSS is Windows only (libxess.dll).
    return sys.platform != 'win32' or ini.get('xess_supported') == '0'


def upscaler_of(ini):
    # The UPSCALERS index tlg.ini picks (TlgSettings::Load: a file from before the row, and every
    # other upscaler, loads as DLSS; anti-aliasing off loads as Built-in).
    if ini.get('aa_row', '0') in ('0', ''):
        return 1
    if ini.get('dlaa', '1') in ('0', ''):
        return 0
    return {'off': 0, 'fsr3': 2, 'fsr4': 3, 'taa': 4, 'xess': 5}.get(ini.get('upscaler'), 1)


def aa_value_of(ini):
    """The upscaler value the video rows show: UPSCALERS' value, or 'none' for the AA row's Off
    (upscaler off at native size with game_smaa=0)."""
    upscaler = UPSCALERS[upscaler_of(ini)][1]
    if upscaler == 'off' and ini.get('game_smaa') == '0' and tlg_run.quality_preset(ini) <= 0:
        return 'none'
    return upscaler


def method_of(preset, upscaler):
    """The METHODS index of a tlg.ini preset and upscaler (TAA runs at native size only)."""
    if preset <= 0 or upscaler in ('taa', 'none'):
        return METHOD_OFF
    return [value for _, value in METHODS].index(upscaler)


def video_choice(old, method, quality, aa):
    """(preset, upscaler) for a pick in the three rows. old: the (preset, upscaler) before it;
    quality and aa: the indexes shown in those rows (they count only while their row was usable)."""
    old_preset, old_upscaler = old
    old_method = method_of(old_preset, old_upscaler)
    aa_free = old_method == METHOD_OFF
    upscaler = AA_CHOICES[aa][1] if aa_free and 0 <= aa < len(AA_CHOICES) else old_upscaler
    if method == METHOD_OFF:
        return 0, upscaler
    preset = 1 + quality if old_method != METHOD_OFF and 0 <= quality < 4 else 1
    return preset, METHODS[method][1]


COLOR_RANGES = {'color_brightness': (-0.5, 0.5), 'color_contrast': (0.5, 1.5),
                'color_saturation': (0.0, 2.0), 'color_gamma': (0.5, 2.0)}
# Graphics dialog: the in-game menu's HDR, Enhancements and Game effects, same tlg.ini keys
# (tlg_settings.cpp). Effects: key -> (default, low, high[, unit]) in percent unless a unit is
# given, the default as shipped (so also the PS4 value).
# 0 = 1024, half the game's size: the new engine only (issue 373); the Classic renderer keeps 2048 for it
SHADOW_SCALES = [0, 1, 2]
# tlg.ini lod_bias is in quarter steps (-12..4 = -3.00..+1.00); default -4 (-1.00), PS4 0.
LOD_BIAS_DEFAULT = -4
ANISO_LEVELS = [0, 2, 4, 8, 16]  # 0 = the game's own (PS4); default 16
EFFECTS = {'ssao': (100, 0, 400), 'bloom': (100, 0, 400), 'ssr': (100, 0, 400), 'motion_blur': (100, 0, 400),
           'vignette_add': (0, 0, 100), 'game_sharpen': (100, 0, 100),
           'fog_distance': (100, 25, 400), 'shadow_distance': (100, 10, 100), 'haze_fringe': (0, 0, 100),
           'boy_wind': (100, 0, 200),
           'tree_wind': (100, 0, 200), 'trico_feathers': (100, 0, 400),
           'fov': (70, 50, 110, '°')}


def open_tip(parent, text, wraplength, place, tip):
    """Opens a pop-up text window. It is put in tip (the close list) before anything else and stays
    hidden until placed: otherwise it shows at the screen's top left for a moment, and a Leave in
    between finds an empty list and the window is never closed (issue #70)."""
    win = tk.Toplevel(parent)
    tip.append(win)
    win.withdraw()
    win.overrideredirect(True)
    tk.Label(win, text=text, background=PANEL, foreground=TEXT_COLOR, relief='solid', borderwidth=1,
             wraplength=wraplength, justify='left', padx=6, pady=4).pack()
    win.update_idletasks()
    if win not in tip:   # closed while being built
        return
    win.geometry('+%d+%d' % place(win))
    win.deiconify()


def add_tooltip(widget, text, click=False):
    """Shows text in a small window next to the pointer while it is over the widget."""
    tip = []

    def hide(_=None):
        while tip:
            win = tip.pop()
            try:
                win.destroy()
            except tk.TclError:
                pass

    def show(event):
        hide()
        open_tip(widget, text() if callable(text) else text, 360,
                 lambda win: (min(event.x_root + 14, widget.winfo_screenwidth() - win.winfo_reqwidth() - 4),
                              min(event.y_root + 14, widget.winfo_screenheight() - win.winfo_reqheight() - 4)),
                 tip)
        # The pointer may have left while the text was built: close it then.
        try:
            under = widget.winfo_containing(widget.winfo_pointerx(), widget.winfo_pointery())
        except KeyError:   # over the open list of a drop-down (Tk's own popdown): not this widget
            under = None
        if tip and (under is None or not str(under).startswith(str(widget))):
            hide()

    widget.bind('<Enter>', show, add='+')
    widget.bind('<Leave>', hide, add='+')
    widget.bind('<Destroy>', hide, add='+')
    if click:
        # A tap on a touch screen: the pointer does not hover, so a tap opens or closes the text.
        widget.bind('<Button-1>', lambda event: hide() if tip else show(event), add='+')


def help_mark(parent, text, *also):
    """A small "?" that shows the help text while the pointer is over it (or over also);
    a click or tap on the "?" opens or closes it too."""
    mark = tk.Label(parent, text='?', foreground=ACCENT, background=PANEL, cursor='question_arrow',
                    font=('TkDefaultFont', 8, 'bold'), padx=5, pady=0, relief='flat',
                    highlightthickness=1, highlightbackground=LINE)
    add_tooltip(mark, text, click=True)
    for widget in also:
        add_tooltip(widget, text)
    return mark


class BenchmarkWindow:
    """The Benchmark window (Debug section): picks the scenes, runs benchmark.Sweep on a worker
    thread and shows the progress; the result is one .zip under <user data>/benchmark/."""

    def __init__(self, app, parent):
        import benchmark
        self.bm = benchmark
        self.app = app
        self.running = False
        self.sweep = None
        self.stop_event = threading.Event()
        self.events = queue.Queue()
        self.zip_path = None

        win = self.win = ttk.Frame(parent, padding=14)
        win.pack(fill='both', expand=True)
        win.columnconfigure(0, weight=1)
        full_count = len(benchmark.default_points())

        ttk.Label(win, text=app.t('bench_text'), wraplength=520, justify='left').grid(
            row=0, column=0, columnspan=3, sticky='w')
        self.mode = tk.StringVar(value='full')
        ttk.Radiobutton(win, text=app.t('bench_full', count=full_count), variable=self.mode, value='full',
                        command=self.refresh).grid(row=1, column=0, sticky='w', pady=(10, 0))
        ttk.Radiobutton(win, text=app.t('bench_pick'), variable=self.mode, value='pick',
                        command=self.refresh).grid(row=2, column=0, sticky='w')
        picker = ttk.Frame(win)
        picker.grid(row=3, column=0, columnspan=3, sticky='ew')
        self.pick = tk.Listbox(picker, selectmode='multiple', height=8, width=54, background=FIELD,
                               foreground=TEXT_COLOR, relief='flat', exportselection=False,
                               selectbackground=ACCENT, selectforeground=BG, font=('TkDefaultFont', 9))
        for stage, area in benchmark.default_points():
            self.pick.insert('end', f'{stage}:{area}')
        bar = ttk.Scrollbar(picker, orient='vertical', command=self.pick.yview)
        self.pick.configure(yscrollcommand=bar.set)
        self.pick.pack(side='left', fill='x', expand=True)
        bar.pack(side='left', fill='y')
        self.pick.bind('<<ListboxSelect>>', lambda _e: self.refresh())
        ttk.Radiobutton(win, text=app.t('bench_custom'), variable=self.mode, value='custom',
                        command=self.refresh).grid(row=4, column=0, sticky='w', pady=(6, 0))
        ttk.Label(win, text=app.t('bench_custom_hint'), wraplength=520, justify='left',
                  foreground=MUTED).grid(row=5, column=0, columnspan=3, sticky='w', pady=(2, 2))
        custom_box = ttk.Frame(win)
        custom_box.grid(row=6, column=0, columnspan=3, sticky='ew')
        custom_box.columnconfigure(0, weight=1)
        self.custom = tk.Text(custom_box, width=56, height=10, background=FIELD,
                              foreground=TEXT_COLOR, insertbackground=TEXT_COLOR, relief='flat',
                              font=('TkDefaultFont', 9))
        # #68: the pasted list survives closing the launcher (pasting is awkward in Steam's
        # gaming mode). Empty setting = the examples.
        self.custom.insert('1.0', app.settings.get('bench_custom_points') or '\n'.join(benchmark.EXAMPLE_POINTS))
        self.custom.grid(row=0, column=0, sticky='ew')
        custom_bar = ttk.Scrollbar(custom_box, orient='vertical', command=self.custom.yview)
        custom_bar.grid(row=0, column=1, sticky='ns')
        self.custom.configure(yscrollcommand=custom_bar.set)
        # Save on every change, not only on a key: a mouse paste (middle click, the Deck's
        # on-screen keyboard) sends no key event, and closing the window skips close().
        self.custom.edit_modified(False)
        self.custom.bind('<<Modified>>', self.custom_changed)

        line = ttk.Frame(win)
        line.grid(row=7, column=0, columnspan=3, sticky='w', pady=(8, 0))
        ttk.Label(line, text=app.t('bench_seconds')).pack(side='left')
        self.seconds = tk.Spinbox(line, from_=10, to=120, increment=5, width=5,
                                  command=self.refresh, background=FIELD, foreground=TEXT_COLOR,
                                  insertbackground=TEXT_COLOR, relief='flat')
        self.seconds.delete(0, 'end')
        self.seconds.insert(0, '40')
        self.seconds.pack(side='left', padx=(6, 0))
        self.seconds.bind('<KeyRelease>', lambda _e: self.refresh())
        # Tricopilot: the game drives Trico himself all through the run (shim: TLG_TRICOPILOT=1).
        self.pilot = tk.BooleanVar(value=False)
        self.pilot_check = ttk.Checkbutton(line, text=app.t('bench_pilot'), variable=self.pilot)
        self.pilot_check.pack(side='left', padx=(20, 0))
        help_mark(line, app.t('bench_pilot_help'), self.pilot_check).pack(side='left', padx=(6, 0))
        # Which camera watches him (shim: TLG_TRICOPILOT_CAM). Picture only, not the numbers.
        self.pilot_cams = [('near', app.t('bench_cam_near')), ('middle', app.t('bench_cam_middle')),
                           ('far', app.t('bench_cam_far')), ('game', app.t('bench_cam_game'))]
        ttk.Label(line, text=app.t('bench_pilot_cam')).pack(side='left', padx=(14, 0))
        self.pilot_cam = tk.StringVar(value=self.pilot_cams[1][1])
        self.pilot_cam_box = ttk.Combobox(line, textvariable=self.pilot_cam, state='readonly',
                                          width=13, values=[name for _k, name in self.pilot_cams])
        self.pilot_cam_box.pack(side='left', padx=(6, 0))
        help_mark(line, app.t('bench_pilot_cam_help'), self.pilot_cam_box).pack(side='left', padx=(6, 0))
        self.estimate = ttk.Label(win, text='', foreground=MUTED)
        self.estimate.grid(row=8, column=0, columnspan=3, sticky='w', pady=(4, 0))

        self.progress = ttk.Progressbar(win, mode='determinate', length=520)
        self.progress.grid(row=9, column=0, columnspan=3, sticky='ew', pady=(10, 0))
        self.status = ttk.Label(win, text='', wraplength=520, justify='left')
        self.status.grid(row=10, column=0, columnspan=3, sticky='w', pady=(4, 0))

        buttons = ttk.Frame(win)
        buttons.grid(row=11, column=0, columnspan=3, sticky='w', pady=(10, 0))
        self.start_button = ttk.Button(buttons, text=app.t('bench_start'), command=self.start)
        self.start_button.pack(side='left')
        self.stop_button = ttk.Button(buttons, text=app.t('bench_stop'), command=self.stop, state='disabled')
        self.stop_button.pack(side='left', padx=(6, 0))
        self.open_button = ttk.Button(buttons, text=app.t('bench_open_folder'), command=self.open_folder,
                                      state='disabled')
        self.open_button.pack(side='left', padx=(6, 0))
        self.refresh()

    def alive(self):
        try:
            return bool(self.win.winfo_exists())
        except tk.TclError:
            return False

    # -- the choices -------------------------------------------------------------------------
    def chosen(self):
        if self.mode.get() == 'full':
            return self.bm.default_points(), []
        if self.mode.get() == 'pick':
            points = self.bm.default_points()
            return [points[i] for i in self.pick.curselection()], []
        return self.bm.parse_points(self.custom.get('1.0', 'end'))

    def custom_changed(self, _event=None):
        if not self.custom.edit_modified():
            return
        self.custom.edit_modified(False)   # re-arms <<Modified>> for the next change
        self.remember_custom()
        self.refresh()

    def remember_custom(self):
        """Save the custom list when it changed (settings.json), so it is back next time."""
        text = self.custom.get('1.0', 'end').strip()
        if text == '\n'.join(self.bm.EXAMPLE_POINTS):
            text = ''
        if text != self.app.settings.get('bench_custom_points', ''):
            self.app.settings['bench_custom_points'] = text
            tlg_run.save_settings(self.app.settings)

    def chosen_seconds(self):
        try:
            return max(5, min(600, int(self.seconds.get())))
        except (tk.TclError, ValueError):
            return 40

    def refresh(self):
        points, _bad = self.chosen()
        mode = self.mode.get()
        self.custom.configure(state='normal' if mode == 'custom' and not self.running else 'disabled')
        self.pick.configure(state='normal' if mode == 'pick' and not self.running else 'disabled')
        self.pilot_check.configure(state='disabled' if self.running else 'normal')
        self.pilot_cam_box.configure(state='disabled' if self.running else 'readonly')
        self.estimate.configure(text=self.app.t(
            'bench_estimate', minutes=self.bm.estimate_minutes(len(points), self.chosen_seconds()),
            count=len(points)))

    def _cam_key(self):
        """The camera the shim wants (near/middle/far/game) for the name shown in the box."""
        name = self.pilot_cam.get()
        for key, shown in self.pilot_cams:
            if shown == name:
                return key
        return 'middle'

    # -- run ---------------------------------------------------------------------------------
    def start(self):
        app = self.app
        if app.process or tlg_run.game_running():
            messagebox.showinfo(app.t('bench_title'), app.t('bench_game_running'), parent=self.win)
            return
        self.remember_custom()
        points, bad = self.chosen()
        if bad:
            messagebox.showerror(app.t('bench_title'),
                                 app.t('bench_bad_points', points=', '.join(bad[:5])), parent=self.win)
            return
        if not points:
            messagebox.showerror(app.t('bench_title'), app.t('bench_no_points'), parent=self.win)
            return
        self.running = True
        self.zip_path = None
        self.stop_event.clear()
        app.stop_music()   # quiet while the game runs; back once the run is done (sync_music)
        app.stop_track()
        self.start_button.configure(state='disabled')
        self.stop_button.configure(state='normal')
        self.open_button.configure(state='disabled')
        self.progress.configure(maximum=len(points), value=0)
        self.refresh()
        notify = lambda kind, **data: self.events.put((kind, data))  # noqa: E731  (worker thread -> queue)
        self.sweep = self.bm.Sweep(app.settings, points, self.chosen_seconds(), notify, self.stop_event,
                                   tricopilot=bool(self.pilot.get()),
                                   tricopilot_cam=self._cam_key())
        threading.Thread(target=self.sweep.run, daemon=True).start()
        self.win.after(200, self.pump)

    def stop(self):
        self.stop_event.set()
        self.stop_button.configure(state='disabled')

    def pump(self):
        app = self.app
        done = False
        while True:
            try:
                kind, data = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == 'point':
                self.progress.configure(value=data['index'])
                self.status.configure(text=app.t('bench_running', index=data['index'] + 1,
                                                 total=data['total'],
                                                 point=f"{data['stage']}:{data['area']}"))
            elif kind == 'row':
                self.progress.step(1)
            elif kind == 'error':
                self.status.configure(text=data['text'])
            elif kind == 'done':
                done = True
                self.zip_path = data.get('zip')
        if done:
            self.running = False
            self.sweep = None
            self.start_button.configure(state='normal')
            self.stop_button.configure(state='disabled')
            if self.zip_path:
                text = app.t('bench_stopped') + ' ' if self.stop_event.is_set() else ''
                self.status.configure(text=text + app.t('bench_done', name=Path(self.zip_path).name))
                self.open_button.configure(state='normal')
            self.refresh()
            return
        if self.alive():
            self.win.after(200, self.pump)

    def open_folder(self):
        if self.zip_path:
            self.app.open(str(Path(self.zip_path).parent))

    def shutdown(self):
        """The launcher closes: end the run and the game with it."""
        if self.running:
            self.stop_event.set()
            if self.sweep:
                self.sweep.kill_game()


def section(parent, text, help_text=None, padding=8):
    """A titled box; with help_text a "?" sits next to the title."""
    box = ttk.LabelFrame(parent, padding=padding)
    title = ttk.Frame(box)
    ttk.Label(title, text=text, style='TLabelframe.Label').pack(side='left')
    if help_text:
        help_mark(title, help_text).pack(side='left', padx=(6, 0))
    box.configure(labelwidget=title)
    return box


def scroll_area(parent, padding=12):
    """A frame inside a canvas: scroll bars show only when the content does not fit. The mouse
    wheel reaches it through the window-wide handler (Launcher.wheel)."""
    holder = ttk.Frame(parent)
    holder.pack(fill='both', expand=True)
    holder.rowconfigure(0, weight=1)
    holder.columnconfigure(0, weight=1)
    canvas = tk.Canvas(holder, background=BG, highlightthickness=0, bd=0, yscrollincrement=24,
                       xscrollincrement=24)
    ybar = ttk.Scrollbar(holder, orient='vertical', command=canvas.yview)
    xbar = ttk.Scrollbar(holder, orient='horizontal', command=canvas.xview)
    canvas.configure(yscrollcommand=ybar.set, xscrollcommand=xbar.set)
    canvas.grid(row=0, column=0, sticky='nsew')
    inner = ttk.Frame(canvas, padding=padding)
    item = canvas.create_window(0, 0, window=inner, anchor='nw')

    def fit(_=None):
        cw, ch = canvas.winfo_width(), canvas.winfo_height()
        rw, rh = inner.winfo_reqwidth(), inner.winfo_reqheight()
        canvas.itemconfigure(item, width=max(cw, rw), height=max(ch, rh))
        canvas.configure(scrollregion=(0, 0, max(cw, rw), max(ch, rh)))
        for bar, need, cell in ((ybar, rh > ch, {'row': 0, 'column': 1, 'sticky': 'ns'}),
                                (xbar, rw > cw, {'row': 1, 'column': 0, 'sticky': 'ew'})):
            if need:
                bar.grid(**cell)
            else:
                bar.grid_remove()

    inner.bind('<Configure>', fit, add='+')
    canvas.bind('<Configure>', fit, add='+')
    canvas.scroll_inner = inner   # marks it for the wheel handler
    canvas.refit = fit            # for content that got shorter (no event tells the canvas)
    return inner


def art_path(settings, name):
    """Official art from the user's own dump (sce_sys); never shipped with the port."""
    for folder in (Path(game_image.safe_files_dir(settings['game_dir'])) / 'sce_sys', tlg_run.REPO_DIR / 'dump' / 'sce_sys'):
        if (folder / name).is_file():
            return folder / name
    return None


def monitor_at(root, x, y):
    """(left, top, width, height) of the monitor at screen point x, y. Tk sees all monitors as one
    screen, so on Linux with two monitors the window was centred across both. xrandr lists them:
    the monitor under the point, else the primary one. Without it (Windows and macOS put the
    window on the main monitor anyway, or no xrandr) the whole screen."""
    whole = (0, 0, root.winfo_screenwidth(), root.winfo_screenheight())
    if os.name == 'nt' or sys.platform == 'darwin':
        return whole
    try:
        listing = subprocess.run(['xrandr', '--listactivemonitors'], capture_output=True, text=True,
                                 timeout=3, env=tlg_run.desktop_env()).stdout
    except (OSError, subprocess.SubprocessError):
        return whole
    monitors, primary = [], None
    # " 0: +*HDMI-1 3840/600x2160/340+0+144  HDMI-1": width/mm x height/mm + left + top.
    for line in listing.splitlines():
        match = re.search(r':\s+\+?(\*?)\S*\s+(\d+)/\d+x(\d+)/\d+\+(-?\d+)\+(-?\d+)', line)
        if not match:
            continue
        width, height, left, top = (int(value) for value in match.groups()[1:])
        monitors.append((left, top, width, height))
        if match.group(1):
            primary = monitors[-1]
    # The smallest one: a monitor that spans the others (a virtual one) must not win.
    for left, top, width, height in sorted(monitors, key=lambda m: m[2] * m[3]):
        if left <= x < left + width and top <= y < top + height:
            return left, top, width, height
    return primary or (monitors[0] if monitors else whole)


def apply_theme(root):
    """Dark warm ttk look on top of clam, for the settings page and every dialog."""
    style = ttk.Style(root)
    try:
        style.theme_use('clam')
    except tk.TclError:
        return
    style.configure('.', background=BG, foreground=TEXT_COLOR, fieldbackground=FIELD, bordercolor=LINE,
                    lightcolor=PANEL, darkcolor=BG, troughcolor=FIELD, insertcolor=TEXT_COLOR,
                    selectbackground=ACCENT, selectforeground=BG, arrowcolor=ACCENT)
    style.map('.', foreground=[('disabled', DIM)], background=[('active', PANEL)])
    style.configure('TLabelframe', background=BG, bordercolor=LINE)
    style.configure('TLabelframe.Label', background=BG, foreground=ACCENT, font=(SERIF, 11))
    style.configure('TButton', background=PANEL, foreground=TEXT_COLOR, bordercolor=LINE, padding=(10, 4))
    style.map('TButton', background=[('pressed', FIELD), ('active', LINE)], bordercolor=[('active', ACCENT)])
    # Scroll bars: a light thumb on the dark trough (the default thumb is BG, hard to see).
    for bar in ('Vertical.TScrollbar', 'Horizontal.TScrollbar'):
        style.configure(bar, background='#6e6656', troughcolor=FIELD, bordercolor=LINE,
                        lightcolor='#6e6656', darkcolor='#6e6656', arrowcolor=TEXT_COLOR)
        style.map(bar, background=[('pressed', ACCENT), ('active', '#8c826e')],
                  lightcolor=[('pressed', ACCENT), ('active', '#8c826e')],
                  darkcolor=[('pressed', ACCENT), ('active', '#8c826e')])
    # Check box and radio button marks: clam draws them 10 px whatever the font, so with larger
    # fonts (Linux at 200% scaling) they were tiny next to their text. Sized from the text instead.
    try:
        ascent, linespace = (tkfont.nametofont('TkDefaultFont', root=root).metrics(key)
                             for key in ('ascent', 'linespace'))
    except tk.TclError:
        ascent, linespace = 13, 17
    mark = max(10, round(ascent * 0.75))
    gap = max(4, round(mark * 0.4))
    indicator = dict(indicatorsize=mark, indicatormargin=(1, 1, gap, 1))
    style.configure('TCheckbutton', background=BG, indicatorbackground=FIELD, indicatorforeground=BG, **indicator)
    style.map('TCheckbutton', indicatorbackground=[('selected', ACCENT)], background=[('active', BG)])
    style.configure('TRadiobutton', background=BG, indicatorbackground=FIELD, **indicator)
    style.map('TRadiobutton', indicatorbackground=[('selected', ACCENT)], background=[('active', BG)])
    for name in ('TCombobox', 'TSpinbox', 'TEntry'):
        style.configure(name, fieldbackground=FIELD, foreground=TEXT_COLOR, background=PANEL)
        style.map(name, fieldbackground=[('readonly', FIELD)], foreground=[('readonly', TEXT_COLOR)],
                  selectbackground=[('readonly', FIELD)], selectforeground=[('readonly', TEXT_COLOR)])
    style.configure('TNotebook', background=BG, bordercolor=LINE)
    style.configure('TNotebook.Tab', background=PANEL, foreground=MUTED, padding=(12, 4))
    style.map('TNotebook.Tab', background=[('selected', BG)], foreground=[('selected', ACCENT)])
    # Rows as tall as the text (the fixed default ran the lines into each other with larger fonts).
    style.configure('Treeview', background=FIELD, fieldbackground=FIELD, foreground=TEXT_COLOR,
                    rowheight=max(20, linespace + 4))
    style.configure('Treeview.Heading', background=PANEL, foreground=MUTED)
    style.configure('Back.TLabel', foreground=MUTED, font=(SERIF, 12))
    style.configure('Play.TButton', font=(SERIF, 13), foreground=ACCENT, bordercolor=ACCENT)
    root.configure(background=BG)
    root.option_add('*Toplevel.background', BG)
    root.option_add('*TCombobox*Listbox.background', FIELD)
    root.option_add('*TCombobox*Listbox.foreground', TEXT_COLOR)
    root.option_add('*TCombobox*Listbox.selectBackground', ACCENT)
    root.option_add('*TCombobox*Listbox.selectForeground', BG)
    root.option_add('*Text.background', FIELD)
    root.option_add('*Text.foreground', MUTED)
    root.option_add('*Listbox.background', FIELD)
    root.option_add('*Listbox.foreground', TEXT_COLOR)


def background_source(settings):
    """The home screen picture: the player's own pick in the user folder, else pic1/pic0 from their dump.
    Nothing is shipped with the port."""
    for name in BACKGROUND_NAMES:
        if (tlg_run.USER_DIR / name).is_file():
            return tlg_run.USER_DIR / name
    return art_path(settings, 'pic1.png') or art_path(settings, 'pic0.png')


def _alpha_png(width, height, alphas, rgb):
    """A width x height PNG (base64) of one colour whose alpha runs along alphas (one value per
    column when height is 1, else one per row): the fades of tk_background."""
    import base64
    import binascii
    import struct
    import zlib
    r, g, b = rgb
    if height == 1:
        rows = [b'\0' + b''.join(bytes((r, g, b, a)) for a in alphas)]
    else:
        rows = [b'\0' + bytes((r, g, b, a)) for a in alphas]

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', binascii.crc32(kind + data) & 0xffffffff)
    png = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))
           + chunk(b'IDAT', zlib.compress(b''.join(rows))) + chunk(b'IEND', b''))
    return base64.b64encode(png).decode('ascii')


def tk_background(source, size, faded=False):
    """home_background without Pillow: the picture cover-fitted to size with Tk's own zoom and
    subsample (nearest pixel; the scale is the smallest fraction z/s that covers the window, s up
    to 2 when enlarging), then the fades as alpha gradients laid over it. Without this the packaged
    launcher showed the picture at its own size in a corner of a large window, with no fade
    behind the menu."""
    if source is None:
        return None
    width, height = max(1, size[0]), max(1, size[1])
    try:
        src = tk.PhotoImage(file=str(source))
    except tk.TclError:
        return None
    w0, h0 = src.width(), src.height()
    if w0 < 1 or h0 < 1:
        return None
    need = max(width / w0, height / h0)
    # Tk subsamples before it zooms, so 7/5 in one copy keeps every 5th pixel and blows it up
    # 7 times (blocks). Enlarging zooms first into a picture s times the window, then subsamples:
    # s stays at 2 at most (that picture is at most 4 window sizes, for a moment).
    top = max(8, int(need) + 1)
    fractions = [(z, s) for z in range(1, top + 1) for s in (1, 2) if z > s] + [(1, s) for s in range(1, 9)]
    zoom, sub = min(((z, s) for z, s in fractions if z / s >= need),
                    key=lambda zs: (zs[0] / zs[1], zs[0]))
    # The part of the picture that lands in the window (centred), in the picture's own pixels.
    fw, fh = min(w0, -(-width * sub // zoom)), min(h0, -(-height * sub // zoom))
    fx, fy = (w0 - fw) // 2, (h0 - fh) // 2
    img = tk.PhotoImage(width=width, height=height)
    if zoom > 1:
        big = tk.PhotoImage(width=width * sub, height=height * sub)
        big.tk.call(big, 'copy', src, '-from', fx, fy, fx + fw, fy + fh, '-zoom', zoom, zoom)
        img.tk.call(img, 'copy', big, '-subsample', sub, sub)
        del big
    else:
        img.tk.call(img, 'copy', src, '-from', fx, fy, fx + fw, fy + fh, '-subsample', sub, sub)
    dark = tuple(int(BG[i:i + 2], 16) for i in (1, 3, 5))

    def lay(alphas, horizontal):
        fade = tk.PhotoImage(data=_alpha_png(len(alphas), 1, alphas, dark) if horizontal
                             else _alpha_png(1, len(alphas), alphas, dark))
        zoom_xy = (1, height) if horizontal else (width, 1)
        img.tk.call(img, 'copy', fade, '-zoom', *zoom_xy, '-compositingrule', 'overlay')
    if faded:
        lay([int(255 * 0.45)] * width, True)
        lay([int(255 * 0.95 * max(0.0, 1 - x / (width * 0.3)) ** 1.2) for x in range(width)], True)
        return img
    lay([int(255 * 0.95 * max(0.0, 1 - x / (width * 0.5)) ** 1.3) for x in range(width)], True)
    lay([int(255 * 0.85 * max(0.0, (y - height * 0.7) / (height * 0.3)) ** 1.6) for y in range(height)], False)
    return img


def home_background(source, size, faded=False):
    """The picture cover-fitted to size, softened and faded into BG on the left and bottom (Pillow);
    faded: blurred and darker, behind an open page. Without Pillow (the packaged launcher ships
    none) tk_background does the same in plain Tk. None when there is no picture."""
    width, height = size
    try:
        from PIL import Image, ImageEnhance, ImageFilter, ImageTk
    except ImportError:
        return tk_background(source, size, faded)
    dark = tuple(int(BG[i:i + 2], 16) for i in (1, 3, 5))
    if source is None:
        img = Image.new('RGB', size, dark)
    else:
        try:
            img = Image.open(source).convert('RGB')
        except OSError:
            return None
        if img.width < img.height * 1.4:
            # Square key art (icon0.png): a blurred, stretched copy fills the window and the sharp
            # picture sits on the right at full height, its left edge melting into the blur.
            sharp = img.resize((round(img.width * height / img.height), height), Image.LANCZOS)
            back = img.resize((width, round(img.height * width / img.width)), Image.BILINEAR)
            back = back.crop((0, (back.height - height) // 2, width, (back.height - height) // 2 + height))
            back = ImageEnhance.Brightness(back.filter(ImageFilter.GaussianBlur(28))).enhance(0.85)
            edge = Image.new('L', (sharp.width, 1))
            feather = sharp.width * 0.35
            edge.putdata([int(255 * min(1.0, x / feather)) for x in range(sharp.width)])
            back.paste(sharp, (width - sharp.width, 0), edge.resize(sharp.size))
            img = back
        else:
            scale = max(width / img.width, height / img.height)
            img = img.resize((max(width, round(img.width * scale)), max(height, round(img.height * scale))),
                             Image.LANCZOS)
            img = img.crop((0, (img.height - height) // 2, width, (img.height - height) // 2 + height))
        img = ImageEnhance.Color(img).enhance(0.9)
        img = ImageEnhance.Brightness(img).enhance(0.92)
        img = Image.blend(img, Image.new('RGB', size, (226, 220, 204)), 0.10)
    if faded:
        img = img.filter(ImageFilter.GaussianBlur(6))
        img = ImageEnhance.Color(img).enhance(0.55)
        img = ImageEnhance.Brightness(img).enhance(0.6)
        left = Image.new('L', (width, 1))
        left.putdata([int(255 * 0.95 * max(0.0, 1 - x / (width * 0.3)) ** 1.2) for x in range(width)])
        return ImageTk.PhotoImage(Image.composite(Image.new('RGB', size, dark), img, left.resize(size)))
    # Fade: strong at the left (menu side) and the bottom (status line), built from two 1-D ramps.
    left = Image.new('L', (width, 1))
    left.putdata([int(255 * 0.95 * max(0.0, 1 - x / (width * 0.5)) ** 1.3) for x in range(width)])
    bottom = Image.new('L', (1, height))
    bottom.putdata([int(255 * 0.85 * max(0.0, (y - height * 0.7) / (height * 0.3)) ** 1.6) for y in range(height)])
    from PIL import ImageChops
    mask = ImageChops.add(left.resize(size), bottom.resize(size))
    img = Image.composite(Image.new('RGB', size, dark), img, mask)
    return ImageTk.PhotoImage(img)


class TexpackBuildWindow:
    """Builds a texture pack from the player's own game copy (experimental, texpack_build): FULL only for
    now, every texture upscaled. The kit and the model are fetched on first use; nothing is installed.
    Closing the window stops the build; started again, it continues where it stopped."""

    def __init__(self, app):
        import texpack_build
        self.tb = texpack_build
        self.app = app
        self.process = None
        self.running = False
        self.stop_event = threading.Event()
        self.events = queue.Queue()
        self.detected = None
        t = app.t

        top = self.top = tk.Toplevel(app.root)
        top.title(t('texbuild_title'))
        top.configure(background=BG)
        top.transient(app.root)
        top.protocol('WM_DELETE_WINDOW', self.close)
        win = ttk.Frame(top, padding=14)
        win.pack(fill='both', expand=True)
        win.columnconfigure(1, weight=1)

        ttk.Label(win, text=t('texbuild_experimental'), foreground=WARN, wraplength=560,
                  justify='left').grid(row=0, column=0, columnspan=2, sticky='w')
        ttk.Label(win, text=t('texbuild_text'), wraplength=560, justify='left').grid(
            row=1, column=0, columnspan=2, sticky='w', pady=(6, 0))
        # FULL is the only kind now; Light (only what the game draws larger than it is) comes later and
        # will be the advised one.
        kind = ttk.Frame(win)
        kind.grid(row=2, column=0, columnspan=2, sticky='w', pady=(10, 0))
        self.kind = tk.StringVar(value='full')
        ttk.Radiobutton(kind, text=t('texbuild_full'), variable=self.kind, value='full').pack(side='left')
        ttk.Radiobutton(kind, text=t('texbuild_light'), variable=self.kind, value='light',
                        state='disabled').pack(side='left', padx=(16, 0))

        ttk.Label(win, text=t('texbuild_gpu')).grid(row=3, column=0, sticky='w', pady=(10, 0))
        amd = 'texbuild_gpu_amd_windows' if texpack_build.SYSTEM == 'windows' else 'texbuild_gpu_amd_linux'
        self.gpus = [('nvidia', t('texbuild_gpu_nvidia')), ('amd', t(amd)), ('cpu', t('texbuild_gpu_cpu'))]
        self.gpu = tk.StringVar(value=self.gpus[2][1])
        self.gpu_box = ttk.Combobox(win, textvariable=self.gpu, state='readonly', width=40,
                                    values=[name for _k, name in self.gpus])
        self.gpu_box.grid(row=3, column=1, sticky='w', padx=6, pady=(10, 0))
        self.gpu_note = ttk.Label(win, text=t('texbuild_detecting'), foreground=MUTED, wraplength=560,
                                  justify='left')
        self.gpu_note.grid(row=4, column=0, columnspan=2, sticky='w')

        ttk.Label(win, text=t('texbuild_name')).grid(row=5, column=0, sticky='w', pady=(6, 0))
        self.name = tk.StringVar(value='Full 4x')
        ttk.Entry(win, textvariable=self.name, width=30).grid(row=5, column=1, sticky='w', padx=6, pady=(6, 0))

        ttk.Label(win, text=t('texbuild_warnings', peak=texpack_build.FULL_PEAK_GB,
                              pack=texpack_build.FULL_PACK_GB),
                  wraplength=560, justify='left').grid(row=6, column=0, columnspan=2, sticky='w', pady=(10, 0))
        self.space = ttk.Label(win, text='', foreground=MUTED)
        self.space.grid(row=7, column=0, columnspan=2, sticky='w', pady=(4, 0))

        self.progress = ttk.Progressbar(win, mode='determinate', length=560, maximum=1000)
        self.progress.grid(row=8, column=0, columnspan=2, sticky='ew', pady=(10, 0))
        self.status = ttk.Label(win, text='', wraplength=560, justify='left')
        self.status.grid(row=9, column=0, columnspan=2, sticky='w', pady=(4, 0))
        buttons = ttk.Frame(win)
        buttons.grid(row=10, column=0, columnspan=2, sticky='w', pady=(10, 0))
        self.start_button = ttk.Button(buttons, text=t('texbuild_start'), command=self.start)
        self.start_button.pack(side='left')
        self.stop_button = ttk.Button(buttons, text=t('texbuild_stop'), command=self.stop, state='disabled')
        self.stop_button.pack(side='left', padx=(6, 0))
        ttk.Button(buttons, text=t('texbuild_open_log'), command=self.open_log).pack(side='left', padx=(6, 0))
        ttk.Button(buttons, text=t('close'), command=self.close).pack(side='left', padx=(6, 0))

        self.show_space()
        threading.Thread(target=self.detect, daemon=True).start()
        top.after(200, self.pump)

    # -- places ------------------------------------------------------------------------------
    def kit_root(self):
        return tlg_run.USER_DIR / 'texpack-kit'

    def pack_root(self):
        return tlg_run.texpack_dir(self.app.settings)

    def pack_dir(self):
        return self.pack_root() / self.name.get().strip()

    def log_path(self):
        return self.pack_root() / (self.name.get().strip() + '.build.log')

    def chosen_gpu(self):
        names = [name for _k, name in self.gpus]
        value = self.gpu.get()
        return self.gpus[names.index(value)][0] if value in names else 'cpu'

    def alive(self):
        try:
            return bool(self.top.winfo_exists())
        except tk.TclError:
            return False

    def show_space(self):
        root = self.pack_root()
        self.space.configure(text=self.app.t('texbuild_free', free=int(self.tb.free_gb(root)), folder=root))

    # -- worker thread -> window -------------------------------------------------------------
    def detect(self):
        self.events.put(('detected', self.tb.detect_gpu()))

    def say(self, key, fraction=None, **fmt):
        self.events.put(('status', key, fraction, fmt))

    def pump(self):
        if not self.alive():
            return
        while True:
            try:
                event = self.events.get_nowait()
            except queue.Empty:
                break
            if event[0] == 'detected':
                self.detected = event[1]
                kit = self.tb.default_kit_gpu(self.detected)
                self.gpu.set(dict(self.gpus)[kit])
                note = {'nvidia': 'texbuild_found_nvidia', 'nvidia-old': 'texbuild_found_nvidia_old',
                        'amd': 'texbuild_found_amd'}.get(self.detected, 'texbuild_found_none')
                self.gpu_note.configure(text=self.app.t(note))
            elif event[0] == 'status':
                _, key, fraction, fmt = event
                self.status.configure(text=self.app.t(key, **fmt),
                                      foreground=WARN if key in ('texbuild_failed', 'texbuild_error') else TEXT_COLOR)
                if fraction is None:
                    self.progress.configure(mode='indeterminate')
                    self.progress.start(15)
                else:
                    self.progress.stop()
                    self.progress.configure(mode='determinate', value=int(fraction * 1000))
            elif event[0] == 'finished':
                self.running = False
                self.process = None
                self.start_button.configure(state='normal')
                self.stop_button.configure(state='disabled')
                self.gpu_box.configure(state='readonly')
                self.show_space()
                if event[1]:
                    self.app.texture_pack_built(event[1])
        self.top.after(200, self.pump)

    # -- start / stop ------------------------------------------------------------------------
    def problem(self):
        """Why the build cannot start (a text key and its values), or None."""
        game = self.app.settings.get('game_dir', '')
        if not game or not Path(game).exists():
            return 'texbuild_no_game', {}
        if game_image.is_zar(game):
            return 'texbuild_zar', {}
        name = self.name.get().strip()
        if not re.fullmatch(r'[\w][\w \-.]{0,59}', name) or name.endswith('.work'):
            return 'texbuild_bad_name', {}
        if (self.pack_dir() / 'index.txt').is_file() and \
                not (self.pack_dir().with_name(name + '.work') / 'png').is_dir():
            return 'texbuild_exists', {'name': name}
        return None

    def start(self):
        bad = self.problem()
        if bad:
            messagebox.showwarning(self.app.t('texbuild_title'), self.app.t(bad[0], **bad[1]), parent=self.top)
            return
        if self.chosen_gpu() == 'nvidia' and self.detected == 'nvidia-old':
            if not messagebox.askyesno(self.app.t('texbuild_title'), self.app.t('texbuild_found_nvidia_old'),
                                       parent=self.top, icon='warning'):
                return
        self.running = True
        self.stop_event.clear()
        self.start_button.configure(state='disabled')
        self.stop_button.configure(state='normal')
        self.gpu_box.configure(state='disabled')
        gpu, game, pack, log = self.chosen_gpu(), self.app.settings['game_dir'], self.pack_dir(), self.log_path()
        threading.Thread(target=self.work, args=(gpu, game, pack, log), daemon=True).start()

    def ask(self, key, **fmt):
        """A yes/no question from the worker thread (asked on the window's thread)."""
        answer, done = [], threading.Event()
        if not self.alive():
            return False

        def show():
            answer.append(messagebox.askyesno(self.app.t('texbuild_title'), self.app.t(key, **fmt),
                                              parent=self.top, icon='warning'))
            done.set()
        self.top.after(0, show)
        done.wait()
        return answer[0]

    def work(self, gpu, game, pack, log):
        tb, root, built = self.tb, self.kit_root(), None
        try:
            self.say('texbuild_fetching')
            manifest = tb.fetch_manifest(gpu)
            kit = tb.installed_kit(root, gpu)
            ready = kit is not None and kit.get('version') == manifest.get('version')
            kit_gb, pack_gb = tb.needed_gb(manifest, ready)
            free_kit, free_pack = tb.free_gb(root), tb.free_gb(pack.parent)
            same_drive = Path(root).resolve().anchor.lower() == Path(pack.parent).resolve().anchor.lower()
            if same_drive and free_pack < kit_gb + pack_gb or free_pack < pack_gb or free_kit < kit_gb:
                need, free, where = (kit_gb + pack_gb, free_pack, pack.parent) if same_drive or free_pack < pack_gb \
                    else (kit_gb, free_kit, root)
                if not self.ask('texbuild_low_space', need=int(need + 0.999), free=int(free), folder=where):
                    self.say('texbuild_stopped', 0)
                    return
            if not self.ask('texbuild_confirm', kit=f'{kit_gb:.1f}', peak=tb.FULL_PEAK_GB, folder=pack.parent):
                self.say('texbuild_ready', 0)
                return

            def progress(label, fraction):
                if fraction is None:
                    self.say('texbuild_unpacking')
                else:
                    self.say('texbuild_downloading', fraction, what=label, percent=int(fraction * 100))
            if not ready:
                kit = tb.install_kit(root, gpu, manifest, progress, self.stop_event.is_set)
            tb.install_model(root, gpu, kit, progress, self.stop_event.is_set)
            if self.stop_event.is_set():
                raise InterruptedError
            pack.parent.mkdir(parents=True, exist_ok=True)
            self.process = tb.start_build(tb.build_command(root, gpu, kit, game, pack), log)
            # Quitting the launcher ends the build too (its workers run in their own process group).
            atexit.register(tb.stop_build, self.process)
            while self.process.poll() is None:
                phase, done, total = tb.build_progress(pack)
                if phase == 'scan':
                    self.say('texbuild_scanning')
                else:
                    self.say(f'texbuild_{phase}', done / total if total else 0, done=done, total=total)
                self.stop_event.wait(3)
            if self.stop_event.is_set():
                raise InterruptedError
            if self.process.returncode == 0 and (pack / 'index.txt').is_file():
                built = pack.name
                self.say('texbuild_done', 1, name=pack.name)
            else:
                self.say('texbuild_failed', 0, log=log)
        except InterruptedError:
            self.say('texbuild_stopped', 0)
        except Exception as error:  # network, disk, a damaged download: shown, the build can start again
            self.say('texbuild_error', 0, error=error)
        finally:
            self.events.put(('finished', built))

    def stop(self):
        self.stop_event.set()
        if self.process is not None:
            self.tb.stop_build(self.process)
        self.stop_button.configure(state='disabled')

    def close(self):
        if self.running:
            if not messagebox.askyesno(self.app.t('texbuild_title'), self.app.t('texbuild_close_running'),
                                       parent=self.top):
                return
            self.stop()
        self.top.destroy()

    def open_log(self):
        path = self.log_path()
        if path.is_file():
            tlg_run.open_external(path)
        else:
            tlg_run.open_external(self.pack_root() if self.pack_root().is_dir() else tlg_run.USER_DIR)


class UpdateWindow:
    """"What's new" (issue #162): the release notes of every release newer than this one, newest first,
    and an Install button that puts the newest release over this folder (updater.py) and starts the
    launcher again. The notes come from GitHub only when this window opens."""

    STEPS = {'download': (0, 700), 'verify': (700, 750), 'extract': (750, 900), 'apply': (900, 1000)}

    def __init__(self, app, fallback_url):
        import release_notes
        import updater
        self.notes, self.updater = release_notes, updater
        self.app = app
        self.fallback_url = fallback_url
        self.current = update_check.own_version(tlg_run.PORT_DIR)
        self.newest = None
        self.running = False
        self.stop_event = threading.Event()
        self.events = queue.Queue()
        t = app.t

        top = self.top = tk.Toplevel(app.root)
        top.title(t('whatsnew_title'))
        top.configure(background=BG)
        top.transient(app.root)
        top.geometry('760x600')
        top.minsize(520, 360)
        top.protocol('WM_DELETE_WINDOW', self.close)
        win = ttk.Frame(top, padding=14)
        win.pack(fill='both', expand=True)
        win.columnconfigure(0, weight=1)
        win.rowconfigure(1, weight=1)

        head = ttk.Frame(win)
        head.grid(row=0, column=0, columnspan=2, sticky='ew')
        self.heading = ttk.Label(head, text=t('whatsnew_loading'), wraplength=700, justify='left')
        self.heading.pack(anchor='w')
        # The release author's messages (> [!IMPORTANT] blocks, release_notes.alerts): English, as written.
        self.banner = tk.Label(head, text='', background=PANEL, foreground=ACCENT, font=(SERIF, 11, 'bold'),
                               wraplength=700, justify='left', anchor='w', padx=12, pady=8,
                               highlightthickness=1, highlightbackground=ACCENT)
        body = tk.Text(win, wrap='word', background=FIELD, foreground=TEXT_COLOR, insertbackground=TEXT_COLOR,
                       relief='flat', borderwidth=0, highlightthickness=1, highlightbackground=LINE,
                       padx=12, pady=10, font=(SERIF, 10), cursor='arrow', spacing1=1, spacing3=1)
        scroll = ttk.Scrollbar(win, orient='vertical', command=body.yview)
        body.configure(yscrollcommand=scroll.set)
        body.grid(row=1, column=0, sticky='nsew', pady=(8, 0))
        scroll.grid(row=1, column=1, sticky='ns', pady=(8, 0))
        self.body = body
        body.tag_configure('release', font=(SERIF, 15, 'bold'), foreground=ACCENT, spacing1=12, spacing3=2)
        body.tag_configure('date', foreground=DIM, font=(SERIF, 9))
        body.tag_configure('h1', font=(SERIF, 13, 'bold'), spacing1=8)
        body.tag_configure('h2', font=(SERIF, 12, 'bold'), spacing1=8)
        body.tag_configure('h3', font=(SERIF, 11, 'bold'), spacing1=6)
        body.tag_configure('bold', font=(SERIF, 10, 'bold'))
        body.tag_configure('italic', font=(SERIF, 10, 'italic'))
        body.tag_configure('code', font=('Consolas' if sys.platform == 'win32' else 'monospace', 9),
                           foreground=ACCENT)
        body.tag_configure('quote', foreground=MUTED, lmargin1=16, lmargin2=16)
        body.tag_configure('bullet', foreground=ACCENT)
        body.tag_configure('rule', foreground=LINE)
        body.tag_configure('link', foreground=ACCENT, underline=True)
        body.tag_bind('link', '<Enter>', lambda _: body.configure(cursor='hand2'))
        body.tag_bind('link', '<Leave>', lambda _: body.configure(cursor='arrow'))
        self.links = {}
        body.configure(state='disabled')

        self.progress = ttk.Progressbar(win, mode='determinate', maximum=1000)
        self.progress.grid(row=2, column=0, columnspan=2, sticky='ew', pady=(10, 0))
        self.status = ttk.Label(win, text='', wraplength=700, justify='left', foreground=MUTED)
        self.status.grid(row=3, column=0, columnspan=2, sticky='w', pady=(4, 0))
        buttons = ttk.Frame(win)
        buttons.grid(row=4, column=0, columnspan=2, sticky='w', pady=(10, 0))
        self.install_button = ttk.Button(buttons, text=t('update_install', tag='…'), command=self.install,
                                         state='disabled')
        self.install_button.pack(side='left')
        ttk.Button(buttons, text=t('update_download_page'), command=self.open_page).pack(side='left', padx=(6, 0))
        self.close_button = ttk.Button(buttons, text=t('close'), command=self.close)
        self.close_button.pack(side='left', padx=(6, 0))

        threading.Thread(target=self.fetch, daemon=True).start()
        top.after(100, self.pump)

    def alive(self):
        try:
            return bool(self.top.winfo_exists())
        except tk.TclError:
            return False

    # -- worker threads -> window --------------------------------------------------------------
    def fetch(self):
        try:
            items = update_check.release_list()
        except Exception:  # noqa: BLE001
            items = None
        self.events.put(('notes', items))

    def work(self, item):
        def progress(step, done, total):
            self.events.put(('progress', step, done, total))
        try:
            launcher = self.updater.install(item, tlg_run.PORT_DIR, self.current, progress, self.stop_event.is_set)
            self.events.put(('installed', launcher))
        except self.updater.UpdateError as error:
            self.events.put(('failed', error.key, error.fmt))
        except Exception as error:  # noqa: BLE001
            self.events.put(('failed', 'update_err_swap', {'path': '?', 'error': error}))

    def pump(self):
        if not self.alive():
            return
        while True:
            try:
                event = self.events.get_nowait()
            except queue.Empty:
                break
            try:
                getattr(self, 'on_' + event[0])(*event[1:])
            except tk.TclError:
                return                          # the window is gone
            except Exception:  # noqa: BLE001 - odd release data must never freeze the window
                if event[0] == 'notes':
                    self.heading.configure(text=self.app.t('whatsnew_offline'))
        try:
            self.top.after(100, self.pump)
        except tk.TclError:
            pass

    # -- window side ---------------------------------------------------------------------------
    def on_notes(self, items):
        t = self.app.t
        if items is None:
            self.heading.configure(text=t('whatsnew_offline'))
            return
        new = update_check.since(self.current, items)
        if not new:
            self.heading.configure(text=t('whatsnew_none', version=self.current or '?'))
            return
        self.newest = new[0]
        self.heading.configure(text=t('whatsnew_since', version=self.current, count=len(new)))
        self.show(new)
        try:
            messages = [message for item in new for message in self.notes.alerts(item['body'])]
        except Exception:  # noqa: BLE001 - no banner rather than no window
            messages = []
        if messages:
            self.banner.configure(text='\n\n'.join(messages))
            self.banner.pack(anchor='w', fill='x', pady=(8, 0))
        reason = self.updater.can_install(tlg_run.PORT_DIR)
        try:
            manual = any(self.notes.manual_install(item['body']) for item in new)
        except Exception:  # noqa: BLE001 - unsure: no one-click install
            manual = True
        if reason is None and manual:
            reason = 'update_manual'        # a release on the way needs a fresh download (e.g. 1.0)
        if reason is None and self.updater.ASSET not in self.newest['assets']:
            reason = 'update_err_no_package'
        self.install_button.configure(text=t('update_install', tag=self.newest['tag']))
        if reason == 'update_manual':     # unpacking over this folder may be wrong for that jump
            self.status.configure(text=t(reason), foreground=WARN)
        elif reason:
            self.status.configure(text=t(reason, tag=self.newest['tag']) + ' ' + t('update_how'))
        else:
            self.install_button.configure(state='normal')
            self.status.configure(text=t('update_keeps'))

    def show(self, releases):
        body = self.body
        body.configure(state='normal')
        for index, item in enumerate(releases):
            if index:
                body.insert('end', '\n')
            body.insert('end', item['tag'], 'release')
            if item['date']:
                body.insert('end', '   ' + item['date'], 'date')
            body.insert('end', '\n')
            try:
                lines = self.notes.render(self.notes.changes(item['body']))
            except Exception:  # noqa: BLE001 - an odd note: show it as it is written
                lines = [[(text, '', None)] for text in str(item.get('body') or '').splitlines()]
            for line in lines:
                for text, style, link in line:
                    tags = tuple(style.split())
                    if 'rule' in tags:
                        text = '─' * 40
                    if link:
                        name = f'link{len(self.links)}'
                        self.links[name] = link
                        body.tag_bind(name, '<Button-1>', lambda _e, url=link: self.app.open_release_page(url))
                        tags += (name,)
                    body.insert('end', text, tags)
                body.insert('end', '\n')
        body.configure(state='disabled')
        body.yview_moveto(0)

    def on_progress(self, step, done, total):
        t = self.app.t
        start, end = self.STEPS.get(step, (0, 1000))
        share = done / total if total else 0
        self.progress['value'] = start + (end - start) * min(share, 1)
        self.step = step
        if step == 'apply':
            self.close_button.configure(state='disabled')   # the swap is short and must not stop half way
        if step == 'download':
            text = t('update_downloading', done=done >> 20, total=(total >> 20) if total else '?')
        else:
            text = t('update_step_' + step)
        self.status.configure(text=text, foreground=MUTED)

    def on_installed(self, launcher):
        self.running = False
        self.progress['value'] = 1000
        self.status.configure(text=self.app.t('update_done', tag=self.newest['tag']), foreground=ACCENT)
        self.top.after(1500, self.restart, launcher)

    def restart(self, launcher):
        try:
            self.updater.restart(launcher)
        except Exception as error:  # noqa: BLE001 - installed, only the restart failed
            messagebox.showinfo(self.app.t('whatsnew_title'), self.app.t('update_restart_by_hand', error=error),
                                parent=self.top)
        self.app.quit()

    def on_failed(self, key, fmt):
        self.running = False
        self.progress['value'] = 0
        fmt = dict(fmt)
        fmt.setdefault('tag', self.newest['tag'] if self.newest else '?')
        self.status.configure(text=self.app.t(key, **fmt), foreground=WARN)
        self.install_button.configure(state='normal')
        self.close_button.configure(state='normal')
        self.updater.cleanup(tlg_run.PORT_DIR)

    def install(self):
        t = self.app.t
        if self.running or not self.newest:
            return
        if self.app.process is not None or self.updater.game_running(tlg_run.PORT_DIR):
            self.status.configure(text=t('update_err_game_running'), foreground=WARN)
            return
        if not messagebox.askyesno(t('whatsnew_title'), t('update_confirm', tag=self.newest['tag']),
                                   parent=self.top):
            return
        self.app.stop_music()
        self.app.stop_track()
        self.running = True
        self.stop_event.clear()
        self.install_button.configure(state='disabled')
        threading.Thread(target=self.work, args=(self.newest,), daemon=True).start()

    def open_page(self):
        self.app.open_release_page(self.newest['url'] if self.newest else self.fallback_url)

    def close(self):
        if self.running:
            if getattr(self, 'step', '') == 'apply':
                return
            if not messagebox.askyesno(self.app.t('whatsnew_title'), self.app.t('update_close_running'),
                                       parent=self.top):
                return
            self.stop_event.set()       # the worker stops at its next piece; nothing is half installed
        self.top.destroy()
        self.app.update_window = None


class Page(ttk.Frame):
    """A launcher page in the main window, standing in for what used to be a pop-up window:
    the window calls the pages make (title, transient, protocol, ...) are accepted and ignored."""

    def __init__(self, app, name):
        super().__init__(app.panel, padding=12)
        self.app, self.name = app, name

    def title(self, text, help_text=None):
        header = ttk.Frame(self)
        header.pack(fill='x', padx=12, pady=(4, 0))
        ttk.Label(header, text=text, font=(SERIF, 18)).pack(side='left')
        if help_text:
            help_mark(header, help_text).pack(side='left', padx=(8, 0), pady=(6, 0))
        return header

    def ignored(self, *_):
        pass

    transient = protocol = minsize = ignored

    def lift(self, *_):
        self.app.show_page(self.name)

    def destroy(self):
        current = self.app.page == self.name and self.winfo_ismapped()
        super().destroy()
        if current and not self.app.building:
            self.app.show_page('home')


class Launcher:
    def __init__(self, root):
        self.root = root
        # The X input method (XIM) only when an input-method engine (Chinese, Japanese, ...) is
        # set up (input_method.use_xim; TLG_LAUNCHER_XIM=1/0 decides outright). With ibus behind
        # XWayland Tk traded XIM messages with it for about a minute before it drew anything
        # (an input context per widget, ~0.1 s round trips); keyboard layouts need no XIM.
        self.xim = (True, 'not X11')
        if root.tk.call('tk', 'windowingsystem') == 'x11':
            self.xim = input_method.use_xim()
            if not self.xim[0]:
                try:
                    root.tk.call('tk', 'useinputmethods', '-displayof', root, 0)
                except tk.TclError:
                    pass
        self.settings = tlg_run.load_settings()
        # RecompLauncher passes the player's game folder it checked (recomplauncher.json).
        if tlg_run.userdata.external_launcher() and os.environ.get('TLG_GAME_DIR'):
            self.settings['game_dir'] = os.environ['TLG_GAME_DIR']
        langpack.apply(langpack.resolve(self.settings.get('ui_language', 'en')))
        tlg_run.select_first_aa(self.settings)   # nothing chosen yet: the Video page shows the pick
        self.process = None
        self.lines = queue.Queue()
        for sequence in ('<MouseWheel>', '<Button-4>', '<Button-5>', '<Shift-MouseWheel>'):
            root.bind_all(sequence, self.wheel, add='+')
        self.build()
        self.recover_practice()
        self.root.after(100, self.pump)
        self.root.after(5000, self.music_tick)
        self.root.after(600, self.arico_notice)

    def arico_notice(self):
        """Once per player (owner 2026-12-25): the Arico Engine is now the default renderer, and how to switch back.
        Marked as shown before it opens, so a closed window never shows it twice. TLG_LAUNCHER_NOTICE=0: never (tests)."""
        if self.settings.get('arico_notice_shown') or os.environ.get('TLG_LAUNCHER_NOTICE') == '0':
            return
        self.settings['arico_notice_shown'] = True
        tlg_run.save_settings(self.settings)
        if self.settings.get('renderer') != 'vulkan':
            return
        try:
            messagebox.showinfo(self.t('arico_notice_title'),
                                self.t('arico_notice', video=self.t('video'), renderer=self.t('renderer'),
                                       default=self.t('renderer_default')), parent=self.root)
        except tk.TclError:
            pass

    def wheel(self, event):
        """The mouse wheel scrolls the scroll area under the pointer (lists and text scroll themselves)."""
        try:
            widget = self.root.winfo_containing(event.x_root, event.y_root)
        except KeyError:   # the open list of a drop-down (Tk's own popdown, not a tkinter widget) scrolls itself
            return
        if widget is None or widget.winfo_class() in ('Text', 'Listbox', 'TCombobox', 'Treeview'):
            return
        while widget is not None and not hasattr(widget, 'scroll_inner'):
            widget = widget.master
        if widget is None:
            return
        steps = -1 if event.num == 4 else 1 if event.num == 5 else (-1 if event.delta > 0 else 1)
        if event.state & 1:   # Shift: sideways
            widget.xview_scroll(steps, 'units')
        else:
            widget.yview_scroll(steps, 'units')

    # -- text ---------------------------------------------------------------------------------
    def t(self, key, **fmt):
        """A UI text in the chosen language. A pack text that does not format (stray or missing
        {placeholder}) falls back to English, so a translation can never break a page (issue #110)."""
        try:
            return TEXT[key].format(**fmt)
        except (KeyError, IndexError, ValueError, AttributeError):
            try:
                return langpack.english()['text'][f'launcher.{key}'].format(**fmt)
            except Exception:  # noqa: BLE001 - last resort: the raw text, never an exception
                return str(TEXT.get(key, key))

    def update_strength(self, ini):
        """The one Sharpening slider (sharpness 0..4 in tlg.ini, shown 0..400%), steps of 5%."""
        try:
            value = min(max(int(round(float(ini.get('sharpness', INI_DEFAULTS['sharpness'])) * 20)) * 5, 0), 400)
        except ValueError:
            value = 150
        self.sharpen_var.set(ini.get('sharpen', INI_DEFAULTS['sharpen']) not in ('0', ''))
        self.sharpen_strength.state(['!disabled' if self.sharpen_var.get() else 'disabled'])
        self.sharpen_value = None  # set() calls strength_moved: no write while it shows the file
        self.sharpen_strength.set(value)
        self.sharpen_value = value
        self.sharpen_shown.configure(text=f'{value}%')
        self.apply_renderer()

    def strength_moved(self, raw):
        if self.sharpen_value is None:
            return
        step = int(round(float(raw) / 5) * 5)
        self.sharpen_shown.configure(text=f'{step}%')
        if step != getattr(self, 'sharpen_value', None):
            self.sharpen_value = step
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'sharpness': f'{step / 100:.2f}'})
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
            self.refresh_preset()

    def theirs(self, *widgets):
        """Widgets of the default renderer's own options: greyed while the Vulkan backend is the renderer
        (merge plan M3 (7)); they come back as the backend gets each feature."""
        self.__dict__.setdefault('their_widgets', []).extend(w for w in widgets if w is not None)

    @staticmethod
    def grid_row_of(widget):
        """(grid container, row) of the row a widget sits in: its own grid cell, or that of the packed frame it is in."""
        while widget is not None:
            try:
                info = widget.grid_info()
            except tk.TclError:
                return None
            if info:
                return widget.master, int(info['row'])
            if not widget.winfo_manager():
                return None
            widget = widget.master  # packed or placed in a frame: the frame's row
        return None

    def show_disabled_labels(self, on):
        """One 'disabled' label at the end of each row of greyed options (owner, 2026-11-16)."""
        for label in getattr(self, 'disabled_labels', {}).values():
            try:
                label.destroy()
            except tk.TclError:
                pass
        self.disabled_labels = {}
        if not on:
            return
        for widget in getattr(self, 'their_widgets', []):
            place = self.grid_row_of(widget)
            if place is None or place in self.disabled_labels:
                continue
            master, row = place
            # after the last column the row uses (its help mark included)
            last = 0
            for slave in master.grid_slaves(row=row):
                info = slave.grid_info()
                last = max(last, int(info['column']) + int(info.get('columnspan', 1)))
            label = ttk.Label(master, text=self.t('renderer_disabled'), foreground=ACCENT)
            label.grid(row=row, column=last, sticky='w', padx=(8, 0))
            self.disabled_labels[place] = label

    def apply_renderer(self):
        """Greys the default renderer's options while the backend is picked (the rows' own rules apply otherwise)."""
        if not tlg_run.backend_on(self.settings):
            if getattr(self, 'disabled_labels', None):
                self.show_disabled_labels(False)
            return
        alive = []
        for widget in getattr(self, 'their_widgets', []):
            try:
                if not widget.winfo_exists():
                    continue
                widget.state(['disabled'])
            except (tk.TclError, AttributeError):
                continue
            alive.append(widget)
        self.their_widgets = alive
        self.show_disabled_labels(True)

    def renderer_changed(self):
        """Renderer picked: their options greyed, or back under their own rules (the rows read tlg.ini again).
        Picking the backend also sets its defaults (tlg_run.BACKEND_DEFAULTS: logos skipped)."""
        if self.settings.get('renderer') == 'vulkan':
            self.settings.update(tlg_run.BACKEND_DEFAULTS)
            tlg_run.save_settings(self.settings)
            for key, value in tlg_run.BACKEND_DEFAULTS.items():
                box, values = getattr(self, 'combo_boxes', {}).get(key, (None, None))
                if box is not None and value in values:
                    box.current(values.index(value))
                if key in self.vars:
                    self.vars[key].set(value)
            self.update_fg()
            if getattr(self, 'video_state', None):
                self.show_video_rows(*self.video_state)  # the Anti-aliasing row is the backend's own
        if not tlg_run.backend_on(self.settings):
            for widget in getattr(self, 'their_widgets', []):
                try:
                    if widget.winfo_exists():
                        widget.state(['!disabled'])
                except (tk.TclError, AttributeError):
                    pass
            self.reload_ini()
            self.update_strength({**INI_DEFAULTS, **tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')})
            self.sync_log_flags()
        self.apply_renderer()
        self.refresh_status()

    def update_fg(self, ini=None):
        """The Frame generation row: greyed out and Off at a 30 FPS game rate, with the reason
        under it; the game treats it as off then and tlg.ini keeps the choice."""
        if ini is None:
            ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
        modes = fg_modes_for(self.settings, ini)
        self.fg_box.configure(state='readonly', values=[FG_NAMES.get(mode, self.t('aa_off')) for mode in modes])
        self.fg_box.current(modes.index(fg_shown(self.settings, ini)))
        if fg_blocked(self.settings, ini):
            self.fg_box.configure(state='disabled')
            self.fg_note.grid()
        else:
            self.fg_note.grid_remove()
        self.apply_renderer()

    def update_aa_note(self, ini):
        # DLSS or FSR 4 stays the choice in tlg.ini; the game runs FSR 3.1 while the card lacks it.
        mode = self.video_state[1]
        notes = {'dlss': (dlss_unsupported, 'aa_no_dlss'), 'fsr4': (fsr4_unsupported, 'aa_no_fsr4'),
                 'xess': (xess_unsupported, 'aa_no_xess')}
        if tlg_run.backend_on(self.settings):
            # the default renderer's DLSS / FSR 4 checks say nothing about the backend; XeSS's does: both renderers use the one libxess.dll check
            # and both write xess_supported (gpu/native/native_vkb_aa.cpp Init), and both run FSR 3.1 where XeSS cannot run
            notes = {'xess': notes['xess']}
        if mode in notes and notes[mode][0](ini):
            self.aa_note.configure(text=self.t(notes[mode][1]))
            self.aa_note.grid()
        else:
            self.aa_note.grid_remove()

    def show_video_rows(self, preset, upscaler):
        """The three rows for a tlg.ini preset and upscaler: the quality choices of the method,
        the anti-aliasing greyed out (showing Off) while an upscaler is the method."""
        method = method_of(preset, upscaler)
        self.video_state = (preset, upscaler)
        self.method_box.current(method)
        keys = tlg_run.PRESET_KEYS[1:5]
        first = 1
        self.quality_box.configure(state='readonly', values=[self.t(key) for key in keys])
        if method == METHOD_OFF:
            self.quality_box.set('')
            self.quality_box.configure(state='disabled')
        else:
            self.quality_box.current(preset - first)
        choices = AA_CHOICES
        values = [value for _, value in choices]
        self.aa_box.configure(state='readonly', values=[self.t(label) for label, _ in choices])
        # An upscaler as the method: the row shows Off, greyed out (user, 2026-11-10), with both renderers (owner 12-26).
        free = method == METHOD_OFF
        self.aa_box.current(values.index(upscaler) if free and upscaler in values else 0)
        if not free:
            self.aa_box.configure(state='disabled')
        self.apply_renderer()

    # -- window -----------------------------------------------------------------------------
    def build(self):
        """The home screen (art, menu, Play) and the pages that open over it: Settings, Video,
        Graphics, Controls and Logs are made here; Advanced and Mods when first opened. Rebuilt on a
        language change."""
        if getattr(self, 'home_job', None):
            self.root.after_cancel(self.home_job)
            self.home_job = None
        if getattr(self, 'controller', None):   # its widgets go with the rebuild
            self.controller.stop()
            self.controller = None
        self.building = True
        for child in self.root.winfo_children():
            child.destroy()
        self.building = False
        root = self.root
        if not hasattr(self, 'version'):
            self.version = update_check.shown_version(tlg_run.PORT_DIR)
        root.title(f'{TITLE} — {self.version}' if self.version else TITLE)
        self.load_art()
        self.home = tk.Canvas(root, highlightthickness=0, bd=0, background=BG,
                              width=HOME_SIZE[0], height=HOME_SIZE[1])
        self.home.pack(fill='both', expand=True)
        self.panel = tk.Frame(self.home, background=BG, highlightthickness=1, highlightbackground=LINE)
        self.vars = {}
        # Play and Clear-cache state for the home screen's canvas buttons (never shown themselves).
        self.play_button = ttk.Button(self.panel, command=self.play)
        self.cache_button = ttk.Button(self.panel, command=self.clear_cache)
        self.status = ttk.Label(self.panel, text='')
        self.build_settings()
        self.build_video()
        self.build_logs()
        self.build_soundtrack()
        self.graphics_window = Page(self, 'graphics')
        self.graphics_window.title(self.t('graphics_title'),
                                   self.t('graphics_hint') + '\n\n' + self.t('graphics_keys') + '\n\n' + self.t('menu_note'))
        self.graphics_body = scroll_area(self.graphics_window)
        self.build_graphics()
        self.build_controls()
        self.home_items = {}
        self.home.bind('<Configure>', lambda _: self.schedule_home())
        page = getattr(self, 'page', 'home')
        self.show_page(page if page in ('home', 'settings', 'video', 'graphics', 'controls', 'logs', 'soundtrack') else 'home')
        self.refresh_status()
        self.start_update_check()

    def start_update_check(self):
        """Once per launcher start, in the background; silent when off, offline or not a release.
        The worker thread never touches Tk: it leaves its answer in a list that the main thread
        picks up (Tk calls from another thread can fail). Nothing here may stop the launcher."""
        try:
            if getattr(self, 'update_checked', False) or not self.settings.get('update_check', True):
                return
            self.update_checked = True
            result = []

            def work():
                try:
                    if (tlg_run.PORT_DIR / 'update').is_dir():   # an update that stopped half way
                        import updater
                        updater.cleanup(tlg_run.PORT_DIR)
                except Exception:  # noqa: BLE001
                    pass
                try:
                    result.append(update_check.check(tlg_run.PORT_DIR))
                except Exception:  # noqa: BLE001
                    result.append(None)

            def pick_up(tries=0):
                try:
                    if not result:
                        if tries < 120:               # 60 s, far past the 5 s request timeout
                            self.root.after(500, pick_up, tries + 1)
                        return
                    found = result[0]
                    if (isinstance(found, tuple) and len(found) == 2
                            and all(isinstance(part, str) for part in found)):
                        self.update_found = found
                        self.schedule_home()
                except Exception:  # noqa: BLE001 - window closed meanwhile, etc.
                    pass
            threading.Thread(target=work, daemon=True).start()
            self.root.after(500, pick_up)
        except Exception:  # noqa: BLE001
            pass

    def build_settings(self):
        """Settings: Game + Audio | Language + Launcher + Debug."""
        win = self.settings_window = Page(self, 'settings')
        win.title(self.t('home_settings'))
        ttk.Label(win, text=f'{EDITION} — CUSA03627 v1.03', foreground=DIM).pack(anchor='w', padx=12)
        main = scroll_area(win)
        for column in (0, 1):
            main.columnconfigure(column, weight=1, uniform='cols')
        pad = {'padx': 6, 'pady': 4}
        left, right = ttk.Frame(main), ttk.Frame(main)
        left.grid(row=0, column=0, sticky='new', **pad)
        right.grid(row=0, column=1, sticky='new', **pad)
        left.columnconfigure(0, weight=1)
        right.columnconfigure(0, weight=1)
        game = section(left, self.t('game'))
        game.grid(sticky='ew', pady=(0, 8))
        game.columnconfigure(0, weight=1)
        for row, key in enumerate(('game_dir', 'texpack_dir')):
            ttk.Label(game, text=self.t(key)).grid(row=row * 2, column=0, columnspan=2, sticky='w')
            var = tk.StringVar(value=self.settings[key])
            var.trace_add('write', lambda *_: self.changed())
            self.vars[key] = var
            ttk.Entry(game, textvariable=var).grid(row=row * 2 + 1, column=0, sticky='ew', pady=(0, 6))
            ttk.Button(game, text=self.t('browse'), command=lambda k=key: self.browse(k)).grid(
                row=row * 2 + 1, column=1, padx=(6, 0), pady=(0, 6))
            if key == 'game_dir':  # a packed game (.zar, issue #72): pick one, or make one
                zar = ttk.Button(game, text=self.t('browse_zar'), command=self.browse_zar)
                zar.grid(row=1, column=2, padx=(6, 0), pady=(0, 6))
                add_tooltip(zar, self.t('browse_zar_tip'))
                pack = ttk.Button(game, text=self.t('pack_zar'), command=self.pack_zar)
                pack.grid(row=1, column=3, padx=(6, 0), pady=(0, 6))
                add_tooltip(pack, self.t('pack_zar_tip'))
        self.vars['texpack_dir'].trace_add('write', lambda *_: self.refresh_texture_pack())
        self.theirs(*game.grid_slaves(row=3))  # the texture packs folder row
        self.apply_renderer()
        audio = section(left, self.t('audio'))
        audio.grid(sticky='ew')
        self.build_sound_output(audio)

        lang = section(right, self.t('language'))
        lang.grid(sticky='ew', pady=(0, 8))
        lang.columnconfigure(1, weight=1)
        self.game_lang_box = None
        self.build_game_language(lang)
        self.build_ui_language(lang, 1)
        self.check(lang, 2, 'skip_logos')
        self.check(lang, 3, 'auto_continue')
        launcher = section(right, self.t('launcher_section'))
        launcher.grid(sticky='ew', pady=(0, 8))
        # The check box on a line of its own: next to the two buttons it ran past the column's
        # right edge with longer texts (Russian) until the window was widened by hand.
        ttk.Button(launcher, text=self.t('home_picture'), command=self.pick_background).grid(
            row=0, column=0, sticky='w')
        ttk.Button(launcher, text=self.t('home_picture_reset'), command=self.reset_background).grid(
            row=0, column=1, sticky='w', padx=(6, 0))
        update_var = tk.BooleanVar(value=bool(self.settings.get('update_check', True)))
        self.vars['update_check'] = update_var
        ttk.Checkbutton(launcher, text=self.t('update_check'), variable=update_var,
                        command=self.changed).grid(row=1, column=0, columnspan=2, sticky='w', pady=(6, 0))
        self.build_trophy_key(right)
        debug = section(right, self.t('debug'))
        debug.grid(sticky='ew')
        self.check(debug, 0, 'level_select')
        self.hint(debug, 0, 3, 'debug_hint')
        self.check(debug, 2, 'debug_logging')
        self.hint(debug, 2, 3, 'debug_logging_hint')

    def build_trophy_key(self, parent):
        """The PS4 trophy key (tlg.ini trophy_key, issue #60; also in the in-game menu's Trophies tab).
        Kept in tlg.ini, with a copy in the launcher settings for the next version (tlg_run.keep_trophy_key)."""
        ini_path = tlg_run.USER_DIR / 'tlg.ini'
        box = section(parent, self.t('trophies_section'))
        box.grid(sticky='ew', pady=(0, 8))
        ttk.Label(box, text=self.t('trophy_key')).grid(row=0, column=0, sticky='w')
        key = tk.StringVar(value=tlg_run.read_ini(ini_path).get('trophy_key', ''))
        entry = ttk.Entry(box, textvariable=key, show='*', width=36)
        entry.grid(row=1, column=0, sticky='w', pady=2)

        status = tk.StringVar()

        def paste(_event=None):
            try:
                key.set(self.root.clipboard_get().strip())   # the whole key: replaces what is in the box
                entry.icursor('end')
            except tk.TclError:
                pass   # nothing on the clipboard, or no text
            return 'break'

        def paste_by_keycode(event):
            # Tk knows Ctrl+V by its letter only, so not on a Cyrillic, Greek... layout: the V key itself.
            if os.name == 'nt' and event.keycode == 0x56:
                return paste()

        entry.bind('<<Paste>>', paste)
        entry.bind('<Control-KeyPress>', paste_by_keycode)
        entry.bind('<Button-3>', paste)

        def save():
            # Checked against the game's own trophy file first; a key that does not open it is not kept.
            npbind = art_path(self.settings, 'npbind.dat')
            result, names = trophy_key.check(npbind.parent if npbind else '', key.get())
            status.set(self.t('trophy_key_' + result, names=names))
            if result in ('format', 'wrong'):
                return
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            self.settings['trophy_key'] = ''.join(key.get().split())
            tlg_run.update_ini(ini_path, {'trophy_key': self.settings['trophy_key']})
            tlg_run.save_settings(self.settings)

        ttk.Button(box, text=self.t('trophy_key_paste'), command=paste).grid(row=1, column=1, sticky='w', padx=(6, 0))
        ttk.Button(box, text=self.t('trophy_key_save'), command=save).grid(row=1, column=2, sticky='w', padx=(6, 0))
        self.hint(box, 1, 3, 'trophy_key_hint')
        ttk.Label(box, textvariable=status, wraplength=420).grid(row=2, column=0, columnspan=4, sticky='w')
        # Pop-up and chime on an unlock (tlg.ini trophy_popup; live, also in the Trophies tab).
        popup = tk.BooleanVar(value=tlg_run.read_ini(ini_path).get('trophy_popup', '0') != '0')
        ttk.Checkbutton(box, text=self.t('trophy_popup'), variable=popup,
                        command=lambda: tlg_run.update_ini(ini_path, {'trophy_popup': int(popup.get())})
                        ).grid(row=3, column=0, columnspan=4, sticky='w', pady=(4, 0))
        ttk.Label(box, text=self.t('trophy_popup_note'), foreground='#e0605a', wraplength=420
                  ).grid(row=4, column=0, columnspan=4, sticky='w')

    def build_sound_output(self, parent):
        """Mute, output device and 'Always send 7.1' (tlg.ini audio_mute / audio_device / audio_surround, also in the
        in-game menu's Controls tab). Kept in tlg.ini only, so a change made in the game stays. The
        device names come from user/audio_devices.txt, which the game writes at every start."""
        ini_path = tlg_run.USER_DIR / 'tlg.ini'
        ini = tlg_run.read_ini(ini_path)
        try:
            names = [n for n in (tlg_run.USER_DIR / 'audio_devices.txt').read_text(encoding='utf-8').splitlines() if n]
        except OSError:
            names = []
        current = ini.get('audio_device', '')
        if current and current not in names:
            names.append(current)
        values = [''] + names
        ttk.Label(parent, text=self.t('audio_device')).grid(row=1, column=0, sticky='w', pady=(6, 0))
        box = ttk.Combobox(parent, values=[self.t('audio_default')] + names, state='readonly', width=36)
        box.current(values.index(current) if current in values else 0)
        box.grid(row=2, column=0, sticky='w', pady=2)
        box.bind('<<ComboboxSelected>>',
                 lambda _: tlg_run.update_ini(ini_path, {'audio_device': values[box.current()]}))
        surround = tk.BooleanVar(value=ini.get('audio_surround', '0') == '1')
        ttk.Checkbutton(parent, text=self.t('audio_surround'), variable=surround,
                        command=lambda: tlg_run.update_ini(ini_path, {'audio_surround': int(surround.get())})
                        ).grid(row=3, column=0, sticky='w', pady=2)
        mute = tk.BooleanVar(value=ini.get('audio_mute', '0') == '1')
        ttk.Checkbutton(parent, text=self.t('audio_mute'), variable=mute,
                        command=lambda: tlg_run.update_ini(ini_path, {'audio_mute': int(mute.get())})
                        ).grid(row=4, column=0, sticky='w', pady=2)
        ttk.Label(parent, text=self.t('audio_hint'), foreground=MUTED, wraplength=380).grid(
            row=5, column=0, sticky='w')

    def build_drool(self, parent):
        """Built-in mods on the Extras page: Trico's drool (its story sits behind the "?": the developers built it
        and switched it off just before release) (tlg.ini trico_drool; the game reads it live, also from
        the in-game Extras tab)."""
        drool = next(item for item in backports_table.MENU if item.key == 'trico_drool')
        # Two columns of equal width (#103); the texts wrap to the column (see rewrap below).
        grid = ttk.Frame(parent)
        grid.pack(fill='x', anchor='w')
        grid.columnconfigure((0, 1), weight=1, uniform='cols')
        texts = []

        def place(box, index):
            box.grid(row=index // 2, column=index % 2, sticky='nsew', pady=(0, 8),
                     padx=(0, 8) if index % 2 == 0 else (8, 0))

        box = section(grid, drool.name, help_text=drool.what)   # texts behind a "?" (user 2026-12-14)
        place(box, 0)
        values = [choice[0] for choice in drool.choices]
        combo = ttk.Combobox(box, values=[choice[1] for choice in drool.choices], state='readonly', width=28)
        chosen = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini').get('trico_drool', drool.default)
        combo.current(values.index(chosen) if chosen in values else 0)
        combo.grid(row=0, column=0, sticky='w')

        def picked():
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'trico_drool': values[combo.current()]})
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload

        combo.bind('<<ComboboxSelected>>', lambda _: picked())
        ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
        for index, key in enumerate(('trico_fur', 'trico_helmet', 'boy_look', 'boy_tattoos', 'mod_treasures', 'mod_horns', 'mod_foxtail', 'mod_plays',
                    'mod_throw_up', 'mod_hints', 'leaf_ao', 'mod_mischief', 'trust_meter'), start=1):
            item = next(i for i in backports_table.MENU if i.key == key)
            mod = section(grid, item.name, help_text=item.what)
            mod.columnconfigure(1, weight=1)   # spare width goes right of the control
            place(mod, index)
            def write(value, k=key):
                tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
                tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {k: value})
                self.ini_stamp = self.ini_files_stamp()

            if item.vtype == 'int':  # a slider (steps of 5)
                try:
                    start = min(max(int(ini.get(key, item.default)), item.lo), item.hi)
                except ValueError:
                    start = int(item.default)
                shown = ttk.Label(mod, text=f'{start}{item.unit}', width=6)
                shown.grid(row=0, column=1, sticky='w', padx=(6, 0))

                def moved(raw, shown=shown, w=write, unit=item.unit, current={'value': start}):
                    step = int(round(float(raw) / 5) * 5)
                    shown.configure(text=f'{step}{unit}')
                    if step != current['value']:
                        current['value'] = step
                        w(step)

                ttk.Scale(mod, from_=item.lo, to=item.hi, value=start, length=240, command=moved).grid(
                    row=0, column=0, sticky='w')
            elif item.choices:  # a list setting
                keys = [choice[0] for choice in item.choices]
                pick = ttk.Combobox(mod, values=[choice[1] for choice in item.choices], state='readonly', width=28)
                now = ini.get(key, item.default)
                pick.current(keys.index(now) if now in keys else 0)
                pick.bind('<<ComboboxSelected>>', lambda _, p=pick, ks=keys, w=write: w(ks[p.current()]))
                pick.grid(row=0, column=0, sticky='w')
            else:
                var = tk.BooleanVar(value=ini.get(key, item.default) not in ('0', ''))
                note = ttk.Label(mod, text='', foreground=ACCENT)

                def ticked(v=var, w=write, k=key, n=note):
                    w('1' if v.get() else '0')
                    if k in tlg_run.MOD_MODEL_KEYS and v.get():   # built only for players who want them (user 2026-11-11)
                        error = tlg_run.build_mod_models(tlg_run.USER_DIR)
                        what = 'horns' if k == 'mod_horns' else 'foxtail'
                        n.configure(text=self.t(f'{what}_failed', error=error) if error else self.t(f'{what}_built'))
                        n.grid(row=2, column=0, sticky='w', pady=(4, 0))

                ttk.Checkbutton(mod, text=item.name, variable=var, command=ticked).grid(row=0, column=0, sticky='w')

        # Wrap to the column, measured from the visible area (not from the boxes: those never
        # shrink below their own text). Below the floor the page scrolls sideways instead.
        def rewrap(event):
            width = max(260, (event.width - 24 - 16) // 2 - 36)
            for label in texts:
                label.configure(wraplength=width)
            parent.master.after(60, parent.master.refit)   # once the new heights have settled
        parent.master.bind('<Configure>', rewrap, add='+')

    def build_gpu_choice(self, parent, row):
        """Video > Graphics card: Automatic or one of the cards Vulkan lists (tlg_run.gpu_list, the
        same order as the game's own choice). Setting gpu_id -> TLG_GPU_ID; a stale index falls
        back to automatic in the game with a log line."""
        names = [f'{name} ({kind})' for name, kind in tlg_run.gpu_list()]
        values = [-1] + list(range(len(names)))
        current = int(self.settings.get('gpu_id', -1))
        if current not in values:
            current = -1
        ttk.Label(parent, text=self.t('gpu')).grid(row=row, column=0, sticky='w', pady=(6, 0))
        box = ttk.Combobox(parent, values=[self.t('gpu_auto')] + [f'{i}: {n}' for i, n in enumerate(names)],
                           state='readonly', width=28)
        box.current(values.index(current))
        box.grid(row=row, column=1, sticky='w', padx=6, pady=2)
        self.hint(parent, row, 2, 'gpu_hint')

        def picked(_):
            self.settings['gpu_id'] = values[box.current()]
            tlg_run.save_settings(self.settings)
        box.bind('<<ComboboxSelected>>', picked)

    def build_display_choice(self, parent, row):
        """Video > Monitor: the main display or one of the monitors the game's SDL lists
        (tlg_run.display_list). Settings display_name / display_index -> TLG_DISPLAY(_INDEX); a
        monitor that is gone stays listed as not connected, and the game then uses the main one."""
        choices = [('', -1, self.t('monitor_main'))]
        for display in tlg_run.display_list():
            details = f"{display['size']}, {display['hz']} Hz" if display['hz'] else display['size']
            if display['main']:
                details += f", {self.t('monitor_main_tag')}"
            choices.append((display['name'], display['index'], f"{display['index'] + 1}: {display['name']} ({details})"))
        name, index = self.settings.get('display_name', ''), int(self.settings.get('display_index', -1))
        current = next((i for i, c in enumerate(choices) if c[0] == name and c[1] == index), None)
        if current is None:
            current = next((i for i, c in enumerate(choices) if name and c[0] == name), None)
        if current is None:
            choices.append((name, index, self.t('monitor_missing', name=name)))
            current = len(choices) - 1
        ttk.Label(parent, text=self.t('monitor')).grid(row=row, column=0, sticky='w', pady=(6, 0))
        # As wide as the graphics card box above; the open list grows to the longest monitor
        # (style postoffset, set just before it opens) so the full names and modes show there.
        labels = [c[2] for c in choices]

        def widen():
            try:
                fonts = [tkfont.nametofont(n) for n in ('TkTextFont', 'TkDefaultFont')]
                need = max(f.measure(t) for f in fonts for t in labels) + 2 * fonts[0].measure('0') + 24
                extra = max(0, need - box.winfo_width())
                ttk.Style(box).configure('Monitor.TCombobox', postoffset=(0, 0, extra, 0))
            except tk.TclError:
                pass
        box = ttk.Combobox(parent, values=labels, state='readonly', width=28,
                           style='Monitor.TCombobox', postcommand=widen)
        box.current(current)
        box.grid(row=row, column=1, sticky='w', padx=6, pady=2)
        self.hint(parent, row, 2, 'monitor_hint')

        def picked(_):
            name, index, _label = choices[box.current()]
            self.settings['display_name'], self.settings['display_index'] = name, index
            tlg_run.save_settings(self.settings)
        box.bind('<<ComboboxSelected>>', picked)

    def build_video(self):
        """Video: display, frame rate, resolution, anti-aliasing, frame generation | video memory."""
        win = self.video_window = Page(self, 'video')
        win.title(self.t('home_video'))
        main = scroll_area(win)
        for column in (0, 1):
            main.columnconfigure(column, weight=1, uniform='cols')
        video = section(main, self.t('display'))
        video.grid(row=0, column=0, sticky='new', padx=6, pady=4)
        video.columnconfigure(1, weight=1)
        self.combo(video, 0, 'display_mode', DISPLAY_MODES, lambda k: self.t(k))
        self.check(video, 1, 'vsync')
        self.check(video, 2, 'show_fps')
        self.build_gpu_choice(video, 3)
        self.build_display_choice(video, 4)
        self.combo(video, 5, 'renderer', tlg_run.RENDERERS, lambda k: self.t('renderer_' + k),
                   on_change=self.renderer_changed)
        self.hint(video, 5, 2, 'renderer_hint')
        self.combo(video, 7, 'frame_rate', tlg_run.FRAME_RATES, lambda k: self.t(f'fps_{k}'),
                   on_change=lambda: (self.update_fg(), self.refresh_status()))
        self.hint(video, 7, 2, 'fps_hint')
        self.combo(video, 8, 'resolution', tlg_run.RESOLUTIONS, tlg_run.resolution_label)
        self.hint(video, 8, 2, 'resolution_hint')
        ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
        # Upscale method, Upscale quality (render size, applied at start) and Anti-aliasing: tlg.ini
        # keys upscaler, dlaa and preset, the in-game menu's Image tab (restart for the render size).
        ttk.Label(video, text=self.t('upscaler')).grid(row=9, column=0, sticky='w', pady=(6, 0))
        self.method_box = ttk.Combobox(video, values=[self.t(label) for label, _ in METHODS],
                                       state='readonly', width=24)
        self.method_box.grid(row=9, column=1, sticky='w', padx=6, pady=(6, 2))
        self.method_box.bind('<<ComboboxSelected>>', lambda _: self.filters_changed())
        self.hint(video, 9, 2, 'upscaler_hint')
        ttk.Label(video, text=self.t('quality')).grid(row=10, column=0, sticky='w', pady=(6, 0))
        self.quality_box = ttk.Combobox(video, state='readonly', width=24)
        self.quality_box.grid(row=10, column=1, sticky='w', padx=6, pady=(6, 2))
        self.quality_box.bind('<<ComboboxSelected>>', lambda _: self.filters_changed())
        help_mark(video, self.t('quality_hint'), *video.grid_slaves(row=10, column=0)).grid(row=10, column=2, sticky='w', padx=(4, 0))
        ttk.Label(video, text=self.t('aa')).grid(row=11, column=0, sticky='w', pady=(6, 0))
        self.aa_box = ttk.Combobox(video, state='readonly', width=24)
        self.aa_box.grid(row=11, column=1, sticky='w', padx=6, pady=(6, 2))
        self.aa_box.bind('<<ComboboxSelected>>', lambda _: self.filters_changed())
        self.hint(video, 11, 2, 'aa_hint')
        self.aa_note = ttk.Label(video, text=self.t('aa_no_dlss'), foreground=MUTED, wraplength=320)
        self.aa_note.grid(row=12, column=0, columnspan=2, sticky='w')
        self.show_video_rows(tlg_run.quality_preset(ini), aa_value_of(ini))
        self.update_aa_note(ini)
        ttk.Label(video, text=self.t('fg_mode')).grid(row=14, column=0, sticky='w', pady=(6, 0))
        self.fg_box = ttk.Combobox(video, state='readonly', width=20)
        self.fg_box.grid(row=14, column=1, sticky='w', padx=6, pady=(6, 2))
        self.fg_box.bind('<<ComboboxSelected>>', lambda _: self.filters_changed())
        self.hint(video, 14, 2, 'fg_hint')
        self.fg_note = ttk.Label(video, text=self.t('fg_blocked'), foreground=MUTED, wraplength=320)
        self.fg_note.grid(row=15, column=0, columnspan=2, sticky='w')
        self.update_fg(ini)
        self.hdr_var = tk.BooleanVar(value=ini.get('hdr10', '0') != '0')

        def hdr_toggled():
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'hdr10': int(self.hdr_var.get())})
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
            self.refresh_preset()
        ttk.Checkbutton(video, text='HDR', variable=self.hdr_var, command=hdr_toggled).grid(
            row=16, column=0, columnspan=2, sticky='w', pady=(6, 0))
        self.hint(video, 16, 2, 'hdr_hint')
        # HDR stays open with the Arico Engine: it reads the same hdr setting
        self.photo_hdr_var = tk.BooleanVar(value=ini.get('photo_hdr', '1') != '0')

        def photo_hdr_toggled():
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'photo_hdr': int(self.photo_hdr_var.get())})
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
        ttk.Checkbutton(video, text=self.t('photo_hdr'), variable=self.photo_hdr_var,
                        command=photo_hdr_toggled).grid(row=17, column=0, columnspan=2, sticky='w')
        self.hint(video, 17, 2, 'photo_hdr_hint')
        # Anti-aliasing and Frame generation stay usable with the backend (DLAA / FSR 3.1 / FSR 4 / TAA / XeSS, DLSS frame generation: tlg_run.backend_aa_env).
        # Upscale method and quality too: the backend upscales at the game's render size (as the in-game menu, work issue 188);
        # greyed only with TLG_VKB_UPSCALE=0, the backend's switch to leave upscaling to the game's own enlarge pass.
        self.theirs(*video.grid_slaves(row=17, column=0))
        if os.environ.get('TLG_VKB_UPSCALE', '1') == '0':
            self.theirs(self.method_box, self.quality_box)
        self.build_aa_filters(video, 18)

        memory = section(main, self.t('memory'))
        memory.grid(row=0, column=1, sticky='new', padx=6, pady=4)
        ttk.Label(memory, text=self.t('vram')).grid(row=0, column=0, sticky='w')
        vram = tk.IntVar(value=int(self.settings['vram_budget_mb']))
        self.vars['vram_budget_mb'] = vram
        spin = ttk.Spinbox(memory, from_=2000, to=24000, increment=200, textvariable=vram, width=8,
                           command=self.changed)
        spin.grid(row=0, column=1, sticky='w', padx=6)
        spin.bind('<FocusOut>', lambda _: self.changed())
        self.hint(memory, 0, 2, 'vram_hint')
        self.theirs(spin)  # their texture cache budget
        self.apply_renderer()

        # texture_cleanup moved to Debug > Flags (2026-11-12).

    def build_debug_flags(self, frame):
        """Debug > Flags: start-up switches for bug reports (tlg_run.DEBUG_FLAGS) and the memory test
        switches (tlg.ini). Launcher only."""
        ttk.Label(frame, text=self.t('flags_warning'), foreground=ACCENT, wraplength=640,
                  justify='left').grid(row=0, column=0, columnspan=3, sticky='w', pady=(0, 8))
        resets = []
        ttk.Button(frame, text=self.t('flags_restore'), command=lambda: [reset() for reset in resets]).grid(
            row=1, column=0, sticky='w')
        row = 2

        def heading(key):
            nonlocal row
            ttk.Label(frame, text=self.t(key), font=('TkDefaultFont', 10, 'bold')).grid(
                row=row, column=0, columnspan=3, sticky='w', pady=(10, 2))
            row += 1

        self.flag_boxes = {}

        def flag_box(name, default):
            nonlocal row
            var = tk.BooleanVar(value=tlg_run.debug_flag_on(self.settings, name))
            self.flag_boxes[name] = (box_holder := [None, var])

            def toggled():
                flags = dict(self.settings.get('debug_flags') or {})
                if var.get() == default:
                    flags.pop(name, None)
                else:
                    flags[name] = var.get()
                self.settings['debug_flags'] = flags
                tlg_run.save_settings(self.settings)
            box = ttk.Checkbutton(frame, text=self.t(name), variable=var, command=toggled)
            box_holder[0] = box
            if tlg_run.their_renderer_flag(name):
                self.theirs(box)
            box.grid(row=row, column=0, columnspan=2, sticky='w', pady=2)
            help_mark(frame, self.t(name + '_hint'), box).grid(row=row, column=2, sticky='w', padx=(4, 0))
            resets.append(lambda: (var.set(default), toggled()))
            row += 1

        box = ttk.Checkbutton(frame, text=self.t('debug_logging'), variable=self.debug_logging_var,
                              command=self.debug_logging_toggled)
        box.grid(row=row, column=0, columnspan=2, sticky='w', pady=2)
        help_mark(frame, self.t('debug_logging_hint'), box).grid(row=row, column=2, sticky='w', padx=(4, 0))
        resets.append(lambda: (self.debug_logging_var.set(False), self.debug_logging_toggled()))
        row += 1
        heading('flags_logging')
        for name, _, _, _, default in tlg_run.DEBUG_FLAGS:
            if name.startswith('log_'):
                flag_box(name, default)
        heading('flags_crash')
        for name, _, _, _, default in tlg_run.DEBUG_FLAGS:
            if name.startswith('flag_'):
                flag_box(name, default)
        heading('flags_game')
        for name, _, _, _, default in tlg_run.DEBUG_FLAGS:
            if name.startswith('game_'):
                flag_box(name, default)
        heading('flags_rdna')
        for name, _, _, _, default in tlg_run.DEBUG_FLAGS:
            if name.startswith('rdna_'):
                flag_box(name, default)
        heading('flags_deck')
        for name, _, _, _, default in tlg_run.DEBUG_FLAGS:
            if name.startswith('deck_'):
                flag_box(name, default)
        # Memory test switches (issue #38; tlg.ini, apply at once), moved from Advanced (2026-11-12).
        heading('flags_memory')
        ini_now = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
        for key, default in (('keep_gpu_textures', '1'), ('arena_release', '1'),
                             ('gc_live_budget', '1'), ('texture_cleanup', '0')):
            var = tk.BooleanVar(value=ini_now.get(key, default) != '0')

            def ini_toggled(key=key, var=var):
                tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
                tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {key: '1' if var.get() else '0'})
                self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
            box = ttk.Checkbutton(frame, text=self.t(key), variable=var, command=ini_toggled)
            box.grid(row=row, column=0, columnspan=2, sticky='w', pady=2)
            self.theirs(box)  # their texture cache and buffer memory
            help_mark(frame, self.t(key + '_hint'), box).grid(row=row, column=2, sticky='w', padx=(4, 0))
            resets.append(lambda var=var, ini_toggled=ini_toggled, on=default == '1': (var.set(on), ini_toggled()))
            row += 1
        self.sync_log_flags()

    def sync_log_flags(self):
        """Advanced logging on: the logging boxes show ticked and greyed (it turns them all on)."""
        for name, (box, var) in getattr(self, 'flag_boxes', {}).items():
            if name in tlg_run.DEBUG_LOG_FLAGS:
                var.set(tlg_run.debug_flag_on(self.settings, name))
                box.state(['disabled'] if self.settings.get('debug_logging') else ['!disabled'])
        self.apply_renderer()

    def build_logs(self):
        """Logs: the game log as it runs, and the logs folder."""
        win = self.logs_window = Page(self, 'logs')
        header = win.title(self.t('home_logs'))
        ttk.Button(header, text=self.t('logs'), command=lambda: self.open(tlg_run.LOG_DIR)).pack(
            side='right', pady=(6, 0))
        ttk.Button(header, text=self.t('report_issue'), command=self.report_issue).pack(
            side='right', padx=(0, 6), pady=(6, 0))
        ttk.Button(header, text=self.t('disc_check'), command=self.check_disc).pack(
            side='right', padx=(0, 6), pady=(6, 0))
        # The same Advanced logging switch as Settings > Debug; shown on Debug > Flags.
        self.debug_logging_var = tk.BooleanVar(value=bool(self.settings.get('debug_logging')))

        def logging_toggled():
            self.settings['debug_logging'] = self.debug_logging_var.get()
            if 'debug_logging' in self.vars:
                self.vars['debug_logging'].set(self.debug_logging_var.get())
            tlg_run.save_settings(self.settings)
            self.sync_log_flags()
        self.debug_logging_toggled = logging_toggled   # the box itself is on the Flags tab
        tabs = ttk.Notebook(win)
        tabs.pack(fill='both', expand=True, padx=12, pady=(8, 12))
        frame = ttk.Frame(tabs, padding=12)
        tabs.add(frame, text=self.t('tab_log'))
        flags_tab = ttk.Frame(tabs)
        tabs.add(flags_tab, text=self.t('tab_flags'))
        self.build_debug_flags(scroll_area(flags_tab, padding=12))
        bench_tab = ttk.Frame(tabs)
        tabs.add(bench_tab, text=self.t('tab_bench'))
        # Taller than the window at 1080p (70% of the screen): scroll bars when it does not fit.
        self.bench_window = BenchmarkWindow(self, scroll_area(bench_tab, padding=0))
        self.log = tk.Text(frame, wrap='none', font=('TkFixedFont', 9), state='disabled',
                           background=FIELD, foreground=MUTED, insertbackground=TEXT_COLOR,
                           highlightthickness=0, relief='flat')
        yscroll = ttk.Scrollbar(frame, command=self.log.yview)
        xscroll = ttk.Scrollbar(frame, orient='horizontal', command=self.log.xview)
        self.log.configure(yscrollcommand=yscroll.set, xscrollcommand=xscroll.set)
        frame.rowconfigure(0, weight=1)
        frame.columnconfigure(0, weight=1)
        self.log.grid(row=0, column=0, sticky='nsew')
        yscroll.grid(row=0, column=1, sticky='ns')
        xscroll.grid(row=1, column=0, sticky='ew')
        for line in getattr(self, 'log_lines', []):   # kept over a language change
            self.append(line, keep=False)

    # -- soundtrack -------------------------------------------------------------------------
    def build_soundtrack(self):
        """Soundtrack: every piece of the game's music (soundtrack.py reads it from the game folder,
        the music tool plays it). The list is read when the page first opens."""
        win = self.soundtrack_window = Page(self, 'soundtrack')
        win.title(self.t('home_soundtrack'), self.t('soundtrack_hint'))
        win = scroll_area(win, padding=0)   # the page scrolls when the window is too small (#103)
        bar = ttk.Frame(win, padding=(12, 8, 12, 0))
        bar.pack(fill='x')
        self.track_button = ttk.Button(bar, text=self.t('soundtrack_play'), command=self.track_play_pause)
        self.track_button.pack(side='left')
        ttk.Button(bar, text=self.t('soundtrack_next'), command=self.track_next).pack(side='left', padx=(6, 0))
        ttk.Button(bar, text=self.t('soundtrack_stop'), command=self.stop_track).pack(side='left', padx=(6, 0))
        self.track_volume = tk.IntVar(value=int(self.settings.get('soundtrack_volume', 80)))
        ttk.Scale(bar, from_=0, to=100, length=140, variable=self.track_volume,
                  command=lambda _: self.track_send(f'volume {self.track_volume.get()}')).pack(side='right')
        ttk.Label(bar, text=self.t('soundtrack_volume')).pack(side='right', padx=(0, 6))
        # Stereo mixes the game's surround music down; 5.1 sends each channel to its own speaker.
        modes = ('stereo', 'surround')
        speakers = ttk.Combobox(bar, values=[self.t('soundtrack_' + m) for m in modes], state='readonly', width=13)
        mode = self.settings.get('soundtrack_speakers', 'stereo')
        speakers.current(modes.index(mode) if mode in modes else 0)
        speakers.bind('<<ComboboxSelected>>', lambda _: self.track_speakers(modes[speakers.current()]))
        speakers.pack(side='right', padx=(0, 18))
        ttk.Label(bar, text=self.t('soundtrack_speakers')).pack(side='right', padx=(0, 6))
        # Second line: what plays, a progress slider to skip through the piece, and the time.
        now = ttk.Frame(win, padding=(12, 8, 12, 0))
        now.pack(fill='x')
        self.track_label = ttk.Label(now, text='', foreground=MUTED, width=50, anchor='w')
        self.track_label.pack(side='left')
        self.track_time = ttk.Label(now, text='', foreground=MUTED, width=11, anchor='e')
        self.track_time.pack(side='right')
        self.track_pos = tk.DoubleVar(value=0.0)
        self.track_dragging = False
        self.track_bar = ttk.Scale(now, from_=0, to=1, variable=self.track_pos, command=self.track_moved)
        self.track_bar.pack(side='left', fill='x', expand=True, padx=(8, 8))
        self.track_bar.bind('<ButtonPress-1>', lambda _: setattr(self, 'track_dragging', True))
        self.track_bar.bind('<ButtonRelease-1>', lambda _: self.track_seek())
        frame = ttk.Frame(win, padding=12)
        frame.pack(fill='both', expand=True)
        tree = self.track_tree = ttk.Treeview(frame, columns=('length',), selectmode='browse')
        tree.heading('#0', text=self.t('home_soundtrack'), anchor='w')
        tree.heading('length', text=self.t('soundtrack_length'), anchor='e')
        # Fixed columns, the list only as wide as they are: the length stays next to the name.
        # Measured in the list's font, so larger fonts (desktop scaling) get wider columns.
        font = tkfont.nametofont('TkDefaultFont', root=self.root)
        heading = tkfont.nametofont('TkHeadingFont', root=self.root)
        tree.column('#0', width=max(580, font.measure('0') * 78), stretch=False, anchor='w')
        tree.column('length', width=max(70, font.measure('00:00') + 24,
                                        heading.measure(self.t('soundtrack_length')) + 24),
                    stretch=False, anchor='e')
        scroll = ttk.Scrollbar(frame, command=tree.yview)
        tree.configure(yscrollcommand=scroll.set)
        tree.pack(side='left', fill='y')
        scroll.pack(side='left', fill='y')
        tree.bind('<Double-1>', lambda _: self.track_start(self.track_selected()))
        tree.bind('<Return>', lambda _: self.track_start(self.track_selected()))
        self.track_tracks = None   # read when the page opens (again after a rebuild)
        self.stop_track()          # a rebuild (language change) starts the page fresh

    def load_soundtrack(self):
        game = self.settings.get('game_dir') or ''
        if self.track_tracks is not None and getattr(self, 'track_game', None) == game:
            return
        self.track_game, self.track_tracks = game, []
        self.track_tree.delete(*self.track_tree.get_children())
        self.track_label.configure(text=self.t('soundtrack_loading'))

        def work():
            try:
                tracks = soundtrack.scan(game, tlg_run.user_dir() / 'cache') if game else []
            except Exception:   # never take the launcher down over the music list
                tracks = []
            self.root.after(0, lambda: self.fill_soundtrack(game, tracks))
        threading.Thread(target=work, daemon=True).start()

    def fill_soundtrack(self, game, tracks):
        if game != self.track_game or not self.track_tree.winfo_exists():
            return
        self.track_tracks = tracks
        tree, parent, stage = self.track_tree, '', None
        for index, track in enumerate(tracks):
            if track['stage'] != stage:
                stage = track['stage']
                parent = tree.insert('', 'end', text=stage, open=True)
            text = self.t('soundtrack_piece', n=track['number'])
            if track.get('name'):
                text += f"   ·  {soundtrack.readable(track['name'])}   ({track['name']})"
            elif track.get('layer'):
                text += f"   ·  {self.t('soundtrack_fight', n=track['layer'])}"
            tree.insert(parent, 'end', iid=f't{index}', text=text,
                        values=(f"{int(track['seconds']) // 60}:{int(track['seconds']) % 60:02d}",))
        minutes = round(sum(t['seconds'] for t in tracks) / 60)
        if not getattr(self, 'track', None):
            self.track_label.configure(text=self.t('soundtrack_count', count=len(tracks), minutes=minutes)
                                       if tracks else self.t('soundtrack_none'))

    def track_selected(self):
        item = self.track_tree.focus()
        if item.startswith('t'):
            return int(item[1:])
        children = self.track_tree.get_children(item) if item else ()
        return int(children[0][1:]) if children else (0 if self.track_tracks else None)

    def track_speakers(self, mode):
        self.settings['soundtrack_speakers'] = mode
        if getattr(self, 'track', None):   # replay the piece from where it was, in the new mix
            at, paused = self.track_pos.get(), self.track_paused
            self.track_start(self.track_index)
            if getattr(self, 'track', None):
                self.track_send(f'seek {at:.2f}')
                if paused:
                    self.track_play_pause()

    def track_start(self, index):
        tracks = self.track_tracks or []
        if index is None or not 0 <= index < len(tracks) or self.process:
            return
        self.stop_track()
        self.stop_music()
        track, tool = tracks[index], tlg_run.music_tool()
        out = Path(tempfile.gettempdir()) / 'tlg-soundtrack.at9'
        try:
            soundtrack.extract(self.track_game, track, out)
            proc = subprocess.Popen([str(tool), str(out), str(self.track_volume.get()), '--track',
                                     self.settings.get('soundtrack_speakers', 'stereo')],
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                    env=tlg_run.pad_tool_env(), text=True, bufsize=1,
                                    creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0)) if tool else None
        except Exception:
            proc = None
        if not proc:
            self.track_label.configure(text=self.t('soundtrack_failed'))
            return
        self.track, self.track_index, self.track_paused = proc, index, False
        self.track_text = f"{track['stage']} · {self.t('soundtrack_piece', n=track['number'])}"
        if track.get('name'):
            self.track_text += f" · {soundtrack.readable(track['name'])}"
        elif track.get('layer'):
            self.track_text += f" · {self.t('soundtrack_fight', n=track['layer'])}"
        self.track_button.configure(text=self.t('soundtrack_pause'))
        self.track_tree.selection_set(f't{index}')
        self.track_tree.focus(f't{index}')
        self.track_tree.see(f't{index}')

        def read():
            for line in proc.stdout:
                self.root.after(0, lambda line=line: self.track_output(proc, line.split()))
            self.root.after(0, lambda: self.track_output(proc, ['exit']))
        threading.Thread(target=read, daemon=True).start()

    def track_output(self, proc, words):
        if proc is not getattr(self, 'track', None) or not words:
            return
        if words[0] == 'pos' and len(words) == 3:
            done, total = float(words[1]), float(words[2])
            self.track_total = total
            self.track_label.configure(text=self.track_text)
            if not self.track_dragging:   # the slider follows the music unless it is being dragged
                self.track_bar.configure(to=max(total, 0.1))
                self.track_pos.set(done)
                self.track_clock(done)
        elif words[0] in ('end', 'exit'):
            ended = words[0] == 'end'
            self.stop_track()
            if ended:   # on to the next piece, like an album
                self.track_start(self.track_index + 1)
            else:
                self.track_label.configure(text=self.t('soundtrack_failed'))

    def track_clock(self, done):
        total = getattr(self, 'track_total', 0.0)
        self.track_time.configure(text=f"{int(done) // 60}:{int(done) % 60:02d} / {int(total) // 60}:{int(total) % 60:02d}")

    def track_moved(self, _value):
        if self.track_dragging and getattr(self, 'track', None):
            self.track_clock(self.track_pos.get())   # the time shows where a release would jump to

    def track_seek(self):
        self.track_dragging = False
        if getattr(self, 'track', None):
            self.track_send(f'seek {self.track_pos.get():.2f}')
        else:
            self.track_pos.set(0.0)

    def track_send(self, command):
        proc = getattr(self, 'track', None)
        try:
            if proc:
                proc.stdin.write(command + '\n')
                proc.stdin.flush()
        except (OSError, ValueError):
            pass
        if command.startswith('volume'):
            self.settings['soundtrack_volume'] = self.track_volume.get()

    def track_play_pause(self):
        if not getattr(self, 'track', None):
            self.track_start(self.track_selected())
            return
        self.track_paused = not self.track_paused
        self.track_send('pause' if self.track_paused else 'resume')
        self.track_button.configure(text=self.t('soundtrack_play' if self.track_paused else 'soundtrack_pause'))

    def track_next(self):
        if getattr(self, 'track', None):
            self.track_start(self.track_index + 1)
        else:
            self.track_start(self.track_selected())

    def stop_track(self):
        proc, self.track = getattr(self, 'track', None), None
        try:
            self.track_button.configure(text=self.t('soundtrack_play'))
            self.track_label.configure(text='')
            self.track_time.configure(text='')
            self.track_pos.set(0.0)
            self.track_dragging = False
        except (AttributeError, tk.TclError):
            pass
        if not proc:
            return
        try:
            proc.stdin.write('quit\n')
            proc.stdin.flush()
            proc.wait(1)
        except (OSError, ValueError, subprocess.TimeoutExpired):
            proc.kill()

    def build_controls(self):
        """Controls: a Controller tab (pad_page.py) and a Keyboard & mouse tab. The game reads both at once."""
        win = self.controls_window = Page(self, 'controls')
        win.title(self.t('home_controls'))
        tabs = self.controls_tabs = ttk.Notebook(win)
        tabs.pack(fill='both', expand=True, padx=12, pady=(6, 12))
        pad_tab, keys_tab = ttk.Frame(tabs), ttk.Frame(tabs)
        tabs.add(pad_tab, text=self.t('home_controller'))
        tabs.add(keys_tab, text=self.t('home_keys'))
        self.controller = pad_page.ControllerPage(self, scroll_area(pad_tab, padding=0),
                                                  (BG, LINE, TEXT_COLOR, MUTED, ACCENT, FIELD))
        tabs.bind('<<NotebookTabChanged>>', lambda _: self.update_controller())
        frame = scroll_area(keys_tab)
        mouse = section(frame, self.t('mouse_section'), self.t('mouse_hint'))
        mouse.grid(row=0, column=0, sticky='nw', pady=(0, 8))
        mouse.columnconfigure(1, weight=1)
        self.check(mouse, 0, 'mouse_enabled')
        self.check(mouse, 1, 'mouse_invert_y')
        ttk.Label(mouse, text=self.t('mouse_sensitivity')).grid(row=2, column=0, sticky='w', pady=(4, 0))
        sens = tk.DoubleVar(value=float(self.settings.get('mouse_sensitivity', 3.0)))
        self.vars['mouse_sensitivity'] = sens
        sens_spin = ttk.Spinbox(mouse, from_=0.1, to=5.0, increment=0.1, format='%.2f', textvariable=sens,
                                width=6, command=self.changed)
        sens_spin.grid(row=2, column=1, sticky='w', padx=6, pady=(4, 0))
        sens_spin.bind('<FocusOut>', lambda _: self.changed())
        self.combo(mouse, 4, 'menu_confirm', ['cross', 'circle'],
                   lambda k: 'Cross (X / A)' if k == 'cross' else 'Circle (O / B)')
        keys = section(frame, self.t('remap_title'), self.t('remap_help'))
        keys.grid(row=1, column=0, sticky='nw')
        self.build_remap(keys, win)

    def update_controller(self):
        # The helper reads the pads only while the Controller tab shows.
        controller = getattr(self, 'controller', None)
        if not controller:
            return
        if self.page == 'controls' and self.controls_tabs.index('current') == 0:
            controller.start()
        else:
            controller.stop()

    # -- home screen ------------------------------------------------------------------------
    def show_page(self, page):
        """'home' is the full picture; any other page opens in the panel over the faded picture."""
        self.page = page
        if not getattr(self, 'sized', False):
            # Always 16:9: 70% of the screen height (at least 1280x720, larger with larger fonts:
            # home_scale), the width from that.
            self.sized = True
            # On the monitor under the mouse (Tk counts all monitors as one screen: monitor_at).
            mx, my, sw, sh = monitor_at(self.root, *self.root.winfo_pointerxy())
            k = self.home_scale()
            h = min(max(round(720 * k), int(sh * 0.7)), sh)
            w = h * 16 // 9
            # Wide enough for the widest page (the panel is the window less round(340 * k), see
            # draw_home), so no page opens cut off on the right behind a horizontal scroll bar:
            # at 200% scaling 70% of a 4K screen left Settings, Graphics and Controls too narrow.
            # At most 90% of the monitor's width; a page that still does not fit scrolls, as before.
            w = max(w, min(self.pages_width() + round(340 * k), sw * 9 // 10))
            h = max(h, w * 9 // 16)
            if w > sw:
                w, h = sw, sw * 9 // 16
            if h > sh:
                w, h = sh * 16 // 9, sh
            self.root.geometry(f'{w}x{h}+{mx + max(0, (sw - w) // 2)}+{my + max(0, (sh - h) // 3)}')
            self.root.minsize(min(round(1280 * k), sw), min(round(720 * k), sh))
            self.root.aspect(16, 9, 16, 9)
        for child in self.panel.pack_slaves():
            child.pack_forget()
        if page != 'home':
            getattr(self, page + '_window').pack(fill='both', expand=True)
        if page == 'soundtrack':
            self.load_soundtrack()
        self.update_controller()
        self.draw_home()

    def pages_width(self):
        """The panel width the widest page asks for: its scroll area's content plus the page's
        padding, the scroll bar and the panel's border."""
        self.root.update_idletasks()
        widths = []

        def walk(widget):
            for child in widget.winfo_children():
                inner = getattr(child, 'scroll_inner', None)
                if inner is not None:
                    widths.append(inner.winfo_reqwidth())
                walk(child)
        walk(self.panel)
        return max(widths, default=0) + 2 * 12 + 2 + round(24 * self.home_scale())

    def schedule_home(self):
        # Redraw once the window stops changing size (the fade is rendered per size).
        if getattr(self, 'home_job', None):
            self.root.after_cancel(self.home_job)
        self.home_job = self.root.after(120, self.draw_home)

    def home_scale(self):
        """How much larger than Tk expects the desktop draws fonts (1 = as expected). The home page
        places its texts at fixed pixel positions; on Linux at 200% scaling (Xft.dpi 192 while Tk
        counts 96 dpi) the fonts came out twice as large and the titles ran into each other."""
        if getattr(self, '_home_scale', None) is None:
            try:
                points = 34
                pixels = points * float(self.root.tk.call('tk', 'scaling'))
                linespace = tkfont.Font(root=self.root, family=SERIF, size=points).metrics('linespace')
                # A serif font's line is 1.1-1.4 times its size; more than that is desktop scaling.
                self._home_scale = max(1.0, linespace / (pixels * 1.4))
            except (tk.TclError, ValueError):
                self._home_scale = 1.0
        return self._home_scale

    def draw_home(self):
        self.home_job = None
        c = self.home
        width, height = c.winfo_width(), c.winfo_height()
        if width <= 1:
            width, height = 1280, 760
        home = self.page == 'home'
        c.delete('all')
        self.home_items = {}
        self.home_art = home_background(background_source(self.settings), (width, height), faded=not home)
        if self.home_art is not None:
            c.create_image(0, 0, image=self.home_art, anchor='nw')
        # Fixed pixel positions, made for fonts drawn at Tk's DPI; scaled up when the desktop draws
        # fonts larger (home_scale), so the titles and the menu never run into each other.
        k = self.home_scale()

        def s(n):
            return round(n * k)
        left = s(64 if home else 48)
        top = s(92 if home else 56)
        c.create_text(left, top, text='T H E   L A S T', anchor='w', fill=MUTED,
                      font=(SERIF, 14 if home else 11), tags='title')
        c.create_text(left, top + s(44 if home else 30), text='G U A R D I A N', anchor='w', fill=TEXT_COLOR,
                      font=(SERIF, 34 if home else 22), tags='title')
        # The Japanese title right under the game's title, as it means the same (user 2026-11-11).
        c.create_text(left, top + s(76 if home else 50), text='人喰いの大鷲トリコ',
                      anchor='w', fill=MUTED, font=('Yu Mincho' if sys.platform == 'win32' else 'serif', 11 if home else 9),
                      tags='title')
        line_y = top + s(100 if home else 66)
        c.create_line(left, line_y, left + s(46), line_y, fill=ACCENT)
        # This port's name under the titles on every page (English only).
        c.create_text(left, s(214 if home else 140), text='   '.join(' '.join(word) for word in EDITION.upper().split()),
                      anchor='w', fill=ACCENT, font=(SERIF, 10 if home else 7), tags='title')
        if home:
            c.create_line(left, s(244), left + s(46), s(244), fill=ACCENT)
        else:
            c.tag_bind('title', '<Button-1>', lambda _: self.show_page('home'))
            c.tag_bind('title', '<Enter>', lambda _: c.configure(cursor='hand2'))
            c.tag_bind('title', '<Leave>', lambda _: c.configure(cursor=''))
        items = [('home_settings', 'settings', lambda: self.show_page('settings')),
                 ('home_video', 'video', lambda: self.show_page('video')),
                 ('home_graphics', 'graphics', self.graphics_dialog),
                 ('home_controls', 'controls', self.controller_dialog),
                 ('home_advanced', 'advanced', self.advanced_dialog),
                 ('home_mods', 'mods', self.mods_dialog),
                 ('home_start', 'start', self.start_dialog),
                 ('home_soundtrack', 'soundtrack', lambda: self.show_page('soundtrack')),
                 ('home_logs', 'logs', lambda: self.show_page('logs')),
                 ('home_quit', None, self.quit)]
        first = s(274 if home else 204)
        step = min(s(38 if home else 36), max(s(28), (height - first - s(120)) // len(items)))
        for index, (key, page, action) in enumerate(items):
            y = first + index * step
            on = page is not None and page == self.page
            item = c.create_text(left + (s(16) if on else 0), y, text=self.t(key), anchor='w',
                                 fill=TEXT_COLOR if on else MUTED,
                                 font=(SERIF, 14 if on else 13 if home else 12))
            if on:
                c.create_oval(left, y - s(3), left + s(6), y + s(3), fill=ACCENT, outline='')
                continue
            dot = c.create_oval(left - s(16), y - s(3), left - s(10), y + s(3), fill=ACCENT, outline='', state='hidden')
            c.tag_bind(item, '<Enter>', lambda _, i=item, d=dot: (c.itemconfig(i, fill=TEXT_COLOR),
                                                                  c.itemconfig(d, state='normal'),
                                                                  c.configure(cursor='hand2')))
            c.tag_bind(item, '<Leave>', lambda _, i=item, d=dot: (c.itemconfig(i, fill=MUTED),
                                                                  c.itemconfig(d, state='hidden'),
                                                                  c.configure(cursor='')))
            c.tag_bind(item, '<Button-1>', lambda _, a=action: a())
        play_text = ' '.join(self.t('play').upper())
        if home:
            status_y, cache_y, status_width = height - s(60), height - s(34), max(s(200), width - s(360))
            right, mid = width - s(64), height - s(60)
            box = c.create_rectangle(right - s(190), mid - s(24), right, mid + s(24), outline=ACCENT, width=1, fill='')
            label = c.create_text(right - s(95), mid, text=play_text, fill=ACCENT, font=(SERIF, 15))
        else:
            status_y, cache_y, status_width = height - s(100), height - s(76), s(230)
            box = c.create_rectangle(left, height - s(56), left + s(190), height - s(16), outline=ACCENT, width=1,
                                     fill=ACCENT)
            label = c.create_text(left + s(95), height - s(36), text=play_text, fill=BG, font=(SERIF, 13))
            c.create_window(s(300), s(40), window=self.panel, anchor='nw', width=width - s(340), height=height - s(80))
        # Menu music on/off, next to the cache link, after it however long the translated link
        # is. The side column of the other pages is narrow: when both do not fit on one line, the
        # music link goes on a line of its own above, and the status moves up with it.
        link_font = tkfont.Font(root=self.root, family=SERIF, size=9)
        music_text = self.t('home_music_on' if self.settings.get('menu_music', True) else 'home_music_off')
        music_x = max(left + s(150), left + link_font.measure(self.t('home_cache')) + s(16))
        music_y = cache_y
        if not home and music_x + link_font.measure(music_text) > s(292):
            music_x, music_y = left, cache_y - link_font.metrics('linespace')
            status_y -= link_font.metrics('linespace')
        # Anchored at the bottom: a long message wraps upward only, so it never covers the cache
        # and music links or PLAY below it (issue #114: the narrow side column took 5 lines).
        self.home_items['status'] = c.create_text(left, status_y + s(9), text='', anchor='sw', fill=MUTED,
                                                  font=(SERIF, 11 if home else 10, 'italic'), width=status_width)
        cache = c.create_text(left, cache_y, text=self.t('home_cache'), anchor='w', fill=MUTED,
                              font=(SERIF, 9), tags='cache')
        c.tag_bind('cache', '<Enter>', lambda _: (c.itemconfig(cache, fill=ACCENT), c.configure(cursor='hand2')))
        c.tag_bind('cache', '<Leave>', lambda _: (c.itemconfig(cache, fill=MUTED), c.configure(cursor='')))
        c.tag_bind('cache', '<Button-1>', lambda _: self.clear_cache())
        # Menu music on/off (saved at once).
        music = c.create_text(music_x, music_y, anchor='w', fill=DIM, font=(SERIF, 9), tags='music',
                              text=music_text)
        c.tag_bind('music', '<Enter>', lambda _: (c.itemconfig(music, fill=ACCENT), c.configure(cursor='hand2')))
        c.tag_bind('music', '<Leave>', lambda _: (c.itemconfig(music, fill=DIM), c.configure(cursor='')))
        c.tag_bind('music', '<Button-1>', lambda _: self.toggle_music(music))
        # This build's version (VERSION file, written by every package build), bottom right.
        if getattr(self, 'version', ''):
            c.create_text(width - s(12), height - s(10), anchor='se', fill=DIM, font=(SERIF, 8), text=self.version)
        # A newer release on GitHub (update_check.py): one clickable line above the status.
        # Drawn last, by draw_update_note(), so it can never keep the rest of the page from working.
        self.home_items.update(play_box=box, play_label=label)
        # A small square next to PLAY copies the start command (Steam, SteamOS).
        if home:
            x0, y0 = right - s(190 + 54), mid - s(24)
        else:
            x0, y0 = left + s(198), height - s(56)
        size = s(48 if home else 40)
        c.create_rectangle(x0, y0, x0 + size, y0 + size, outline=DIM, width=1, fill='', tags='copycmd')
        c.create_text(x0 + size / 2, y0 + size / 2, text='⧉', fill=MUTED, font=(SERIF, 14 if home else 12),
                      tags=('copycmd', 'copycmd_glyph'))
        tip = []

        def enter(event):
            c.itemconfig('copycmd_glyph', fill=ACCENT)
            c.configure(cursor='hand2')
            if not tip:
                open_tip(c, self.t('copy_command_tip'), 320,
                         lambda win: (min(event.x_root + 14, c.winfo_screenwidth() - win.winfo_reqwidth() - 4),
                                      event.y_root - win.winfo_reqheight() - 10),
                         tip)

        def leave(_):
            c.itemconfig('copycmd_glyph', fill=MUTED)
            c.configure(cursor='')
            while tip:
                tip.pop().destroy()
        c.tag_bind('copycmd', '<Enter>', enter)
        c.tag_bind('copycmd', '<Leave>', leave)
        c.tag_bind('copycmd', '<Button-1>', lambda _: self.copy_command())
        for tag in (box, label):
            c.tag_bind(tag, '<Enter>', lambda _: self.hover_play(True))
            c.tag_bind(tag, '<Leave>', lambda _: self.hover_play(False))
            c.tag_bind(tag, '<Button-1>', lambda _: self.play() if self.play_ready() else None)
        self.refresh_home()
        self.draw_update_note(left, status_y - s(24))

    def draw_update_note(self, x, y):
        """The 'new release' line (update_check.py), clickable. Optional: any failure here only
        leaves the line out; the page stays complete (issue #110: it once broke the whole page)."""
        try:
            found = getattr(self, 'update_found', None)
            if not found:
                return
            tag, url = found
            if not url.startswith(update_check.RELEASES):
                url = update_check.RELEASES
            c = self.home
            c.create_text(x, y - 16, anchor='w', fill=ACCENT, font=(SERIF, 10), tags='update',
                          text=self.t('update_available', tag=tag))
            # How to install it (issue #162): the zip has no user/ folder, so unpacking over the
            # old one keeps saves and settings.
            c.create_text(x, y, anchor='w', fill=MUTED, font=(SERIF, 9), tags='update',
                          text=self.t('update_how'))
            c.tag_bind('update', '<Enter>', lambda _: c.configure(cursor='hand2'))
            c.tag_bind('update', '<Leave>', lambda _: c.configure(cursor=''))
            c.tag_bind('update', '<Button-1>', lambda _: self.open_whats_new(url))
        except Exception as error:  # noqa: BLE001
            print(f'update notice left out: {error!r}', file=sys.stderr)

    def open_whats_new(self, url):
        """The "What's new" window (notes + Install); the release page when the window cannot open."""
        try:
            window = getattr(self, 'update_window', None)
            if window and window.alive():
                window.top.lift()
                return
            self.update_window = UpdateWindow(self, url)
        except Exception as error:  # noqa: BLE001
            print(f'what\'s new window failed: {error!r}', file=sys.stderr)
            self.open_release_page(url)

    @staticmethod
    def open_release_page(url):
        try:
            # The packaged Linux launcher must not hand its own libraries to the browser.
            tlg_run.open_external(url)
        except Exception:  # noqa: BLE001 - no browser: nothing happens
            pass

    def play_ready(self):
        return str(self.play_button.cget('state')) == 'normal'

    def hover_play(self, on):
        ready = self.play_ready()
        on = on and ready
        if self.page != 'home':
            self.home.itemconfig(self.home_items['play_box'], fill='#f0cc93' if on else ACCENT if ready else LINE)
        else:
            self.home.itemconfig(self.home_items['play_box'], fill=ACCENT if on else '')
            self.home.itemconfig(self.home_items['play_label'], fill=BG if on else ACCENT if ready else DIM)
        self.home.configure(cursor='hand2' if on else '')

    def refresh_home(self):
        if (not getattr(self, 'home_items', None) or 'status' not in self.home_items
                or not self.status.winfo_exists() or not self.home.winfo_exists()):
            return
        text = self.status.cget('text')
        if self.process:
            text = f"{self.t('home_running')}  ·  {text}"
        self.home.itemconfig(self.home_items['status'], text=text, fill=MUTED)
        ready = self.play_ready()
        if self.page != 'home':
            self.home.itemconfig(self.home_items['play_box'], outline=ACCENT if ready else LINE,
                                 fill=ACCENT if ready else LINE)
            self.home.itemconfig(self.home_items['play_label'], fill=BG if ready else DIM)
        else:
            self.home.itemconfig(self.home_items['play_box'], outline=ACCENT if ready else DIM, fill='')
            self.home.itemconfig(self.home_items['play_label'], fill=ACCENT if ready else DIM)

    def pick_background(self):
        path = filedialog.askopenfilename(title=self.t('home_picture'),
                                          filetypes=['Images'])
        if not path:
            return
        tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
        self.reset_background(redraw=False)
        suffix = '.jpg' if path.lower().endswith(('.jpg', '.jpeg')) else '.png'
        target = tlg_run.USER_DIR / ('launcher_background' + suffix)
        target.write_bytes(Path(path).read_bytes())  # a copy: the picture stays the player's own
        self.draw_home()

    def reset_background(self, redraw=True):
        for name in BACKGROUND_NAMES:
            (tlg_run.USER_DIR / name).unlink(missing_ok=True)
        if redraw:
            self.draw_home()

    def load_art(self):
        """Window icon (the port's tlg.png) and a 480x135 banner (a band of pic1.png from the dump, when present)."""
        self.banner = getattr(self, 'banner', None)
        if getattr(self, 'art_loaded', False):
            return
        self.art_loaded = True
        try:
            icon = tlg_run.PORT_DIR / 'launcher' / 'tlg.png'  # the port's own icon
            if icon.is_file():
                self.icon = tk.PhotoImage(file=str(icon))
                self.root.iconphoto(True, self.icon)
            picture = art_path(self.settings, 'pic1.png') or art_path(self.settings, 'pic0.png')
            if picture:
                full = tk.PhotoImage(file=str(picture))
                band = full.width() * 9 // 32           # a 32:9 band from the middle of the image
                top = (full.height() - band) // 2
                self.banner = tk.PhotoImage()
                self.banner.tk.call(self.banner, 'copy', full, '-from', 0, top, full.width(), top + band,
                                    '-subsample', 4, 4)  # Tk command: same on every Python version
        except tk.TclError:
            self.banner = None

    def build_aa_filters(self, parent, row):
        """Sharpening on the Video page next to the upscaler (user, 2026-11-07); tlg.ini at once."""
        ini = dict(INI_DEFAULTS)
        ini.update({k: v for k, v in tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini').items() if k in ini})
        self.ini_vars = getattr(self, 'ini_vars', {})
        name = ttk.Label(parent, text=self.t('sharpening'))
        name.grid(row=row + 1, column=0, sticky='w')
        cell = ttk.Frame(parent)
        cell.grid(row=row + 1, column=1, sticky='w', padx=6, pady=2)
        # One Sharpening setting (2026-11-07): sharpen + sharpness, used by the AA step or by CAS.
        self.sharpen_var = tk.BooleanVar(value=ini['sharpen'] not in ('0', ''))
        box = ttk.Checkbutton(cell, variable=self.sharpen_var, command=self.filters_changed)
        box.pack(side='left')
        # The box says what a click does (issue #126); the full help stays on the name and the "?".
        add_tooltip(box, lambda: self.t('sharpening_disable' if self.sharpen_var.get() else 'sharpening_enable'))
        # The question mark in the hint column like every other row (issue #126).
        self.hint_mark(parent, 'sharpening_hint', name).grid(row=row + 1, column=2, sticky='w', padx=(4, 0))
        self.sharpen_shown = ttk.Label(cell, width=5)
        self.sharpen_strength = ttk.Scale(cell, from_=0, to=400, length=110, command=self.strength_moved)
        self.sharpen_strength.pack(side='left', padx=(8, 4))
        self.sharpen_shown.pack(side='left')
        self.theirs(box, self.sharpen_strength)
        self.update_strength(ini)

    def build_filters(self, parent, row):
        """Color adjustments, read from and written to tlg.ini right away (Sharpening: build_aa_filters)."""
        ttk.Separator(parent).grid(row=row + 1, column=0, columnspan=3, sticky='ew', pady=(8, 4))
        ini = dict(INI_DEFAULTS)
        ini.update({k: v for k, v in tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini').items() if k in ini})
        self.ini_vars = getattr(self, 'ini_vars', {})
        var = tk.BooleanVar(value=ini['color_adjust'] not in ('0', ''))
        self.ini_vars['color_adjust'] = var
        ttk.Checkbutton(parent, text=self.t('color_adjust'), variable=var, command=self.filters_changed).grid(
            row=row + 4, column=0, columnspan=2, sticky='w', pady=2)
        for index, key in enumerate(COLOR_RANGES):
            low, high = COLOR_RANGES[key]
            ttk.Label(parent, text=self.t(key)).grid(row=row + 5 + index, column=0, sticky='w', padx=(16, 0))
            var = tk.StringVar(value=ini[key])
            self.ini_vars[key] = var
            spin = ttk.Spinbox(parent, from_=low, to=high, increment=0.05, format='%.2f', textvariable=var,
                               width=6, command=self.filters_changed)
            spin.grid(row=row + 5 + index, column=1, sticky='w', padx=6, pady=1)
            spin.bind('<FocusOut>', lambda _: self.filters_changed())

    def build_preset(self, parent, row):
        """The in-game menu's graphics presets (preset_share.game_presets): every look setting and the
        texture pack at once, written to tlg.ini."""
        ttk.Label(parent, text=self.t('graphics_preset')).grid(row=row + 1, column=0, sticky='w')
        self.preset_box = ttk.Combobox(parent, state='readonly', width=28)
        self.preset_box.grid(row=row + 1, column=1, sticky='w', padx=6, pady=2)
        self.preset_box.bind('<<ComboboxSelected>>', lambda _: self.preset_picked())
        # Save as preset: the current tlg.ini under a name, the same file the in-game menu writes
        # (an existing preset with the name is replaced).
        ttk.Label(parent, text=self.t('preset_save')).grid(row=row + 2, column=0, sticky='w')
        save = ttk.Frame(parent)
        save.grid(row=row + 2, column=1, sticky='w', padx=6, pady=2)
        name = tk.StringVar()
        ttk.Entry(save, textvariable=name, width=20).pack(side='left')

        def save_preset():
            ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
            saved = preset_share.save_game_preset(tlg_run.USER_DIR / 'presets', name.get(), ini)
            if saved is None:
                messagebox.showwarning(self.t('preset_save'), self.t('preset_save_bad'), parent=self.root)
                return
            name.set('')
            self.ini_stamp = self.ini_files_stamp()
            self.refresh_preset()

        ttk.Button(save, text=self.t('preset_save_button'), command=save_preset).pack(side='left', padx=(6, 0))
        self.hint(parent, row + 1, 2, 'graphics_preset_hint')
        # Texture pack: tlg.ini texture_pack (a pack folder's name or off), the in-game Image row.
        ttk.Label(parent, text=self.t('texture_pack')).grid(row=row + 4, column=0, sticky='w', pady=(6, 0))
        self.pack_box = ttk.Combobox(parent, state='readonly', width=24)
        self.pack_box.grid(row=row + 4, column=1, sticky='w', padx=6, pady=(6, 2))
        self.pack_box.bind('<<ComboboxSelected>>', lambda _: self.texture_pack_picked())
        self.hint(parent, row + 4, 2, 'texture_pack_hint')
        ttk.Button(parent, text=self.t('texbuild_button'), command=self.open_texbuild).grid(
            row=row + 5, column=1, sticky='w', padx=6, pady=(0, 2))
        # the preset list stays usable under the Arico Engine: the Steam Deck entries live in it
        self.theirs(self.pack_box, *save.winfo_children())
        self.refresh_preset()
        self.refresh_texture_pack()
        self.ini_stamp = self.ini_files_stamp()
        if not getattr(self, 'watching_ini', False):  # build() runs again on a language change
            self.watching_ini = True
            self.root.after(1000, self.watch_ini)

    def ini_files_stamp(self):
        """Changes when tlg.ini or the presets folder changes (the in-game menu saves them)."""
        paths = [tlg_run.USER_DIR / 'tlg.ini', *sorted((tlg_run.USER_DIR / 'presets').glob('*.ini'))]
        return tuple((str(path), path.stat().st_mtime_ns) for path in paths if path.is_file())

    def watch_ini(self):
        """Shows what the game saved in tlg.ini or the presets folder while the launcher is open."""
        stamp = self.ini_files_stamp()
        if stamp != self.ini_stamp:
            self.ini_stamp = stamp
            self.reload_ini()
        self.root.after(1000, self.watch_ini)

    def reload_ini(self):
        """The rows that show tlg.ini values read it again."""
        ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
        self.show_video_rows(tlg_run.quality_preset(ini), aa_value_of(ini))
        self.update_fg(ini)
        self.update_aa_note(ini)
        self.hdr_var.set(ini.get('hdr10', '0') != '0')
        self.photo_hdr_var.set(ini.get('photo_hdr', '1') != '0')
        # Its sliders show the old values; rebuilt after, not from inside one of its own events.
        self.root.after_idle(self.rebuild_graphics)

    def rebuild_graphics(self):
        if not self.graphics_body.winfo_exists():
            return
        for child in self.graphics_body.winfo_children():
            child.destroy()
        self.build_graphics()

    def refresh_texture_pack(self):
        """Lists the packs in the texture packs folder and shows the one tlg.ini picks."""
        if not getattr(self, 'pack_box', None):
            return  # build() is still making the rows
        # The folder row's text, not self.settings: this runs from that row's trace too.
        folder = {**self.settings, 'texpack_dir': self.vars['texpack_dir'].get()}
        self.texture_packs = tlg_run.texture_packs(tlg_run.texpack_dir(folder))
        self.pack_box.configure(values=[self.t('texture_pack_off'), *self.texture_packs],
                                postcommand=self.refresh_texture_pack)
        current = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini').get('texture_pack', 'off')
        if current.isdigit():  # older tlg.ini: a 1-based index
            current = self.texture_packs[int(current) - 1] if 0 < int(current) <= len(self.texture_packs) else 'off'
        self.pack_box.set(current if current in self.texture_packs else self.t('texture_pack_off'))

    def open_texbuild(self):
        """The texture pack build window (experimental); one at a time."""
        old = getattr(self, 'texbuild_win', None)
        if old is not None and old.alive():
            old.top.lift()
            return
        self.texbuild_win = TexpackBuildWindow(self)

    def texture_pack_built(self, name):
        """A finished build: picked in tlg.ini and shown in the pack row."""
        tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
        tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'texture_pack': name})
        self.ini_stamp = self.ini_files_stamp()
        if getattr(self, 'pack_box', None) is not None and self.pack_box.winfo_exists():
            self.refresh_texture_pack()
            self.refresh_preset()

    def texture_pack_picked(self):
        index = self.pack_box.current()
        if index < 0:
            return
        tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
        tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini',
                           {'texture_pack': self.texture_packs[index - 1] if index else 'off'})
        self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
        self.refresh_preset()

    def preset_label(self, index, name):
        builtin = ('preset_stock', 'preset_recommended', 'preset_lowend', 'deck_preset_fsr4')
        return self.t(builtin[index]) if index < len(builtin) else name

    def refresh_preset(self):
        """Lists the presets (the folder may have new ones) and shows the one tlg.ini equals."""
        self.presets = preset_share.launcher_presets(tlg_run.USER_DIR / 'presets')
        ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
        names = [self.preset_label(i, name) for i, (name, _) in enumerate(self.presets)]
        self.preset_box.configure(values=names, postcommand=self.refresh_preset)
        current = preset_share.current_preset(self.presets, ini, self.settings)
        self.preset_box.set(names[current] if current >= 0 else self.t('preset_custom'))

    def preset_picked(self):
        index = self.preset_box.current()
        if index < 0:
            return
        tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
        ini_path = tlg_run.USER_DIR / 'tlg.ini'
        old_ini = tlg_run.read_ini(ini_path)
        values = {**self.presets[index][1], 'game_smaa': 1}  # as the in-game menu (SetUpscaler)
        old_renderer = self.settings.get('renderer', 'vulkan')
        if index in preset_share.DECK_INDEXES:  # a Steam Deck entry: its resolution, frame rate, engine and flags too
            preset_share.remember_before_deck(self.settings, old_ini)
            preset_share.deck_flags_on(self.settings)
            new_settings = {**preset_share.DECK_SETTINGS, **preset_share.DECK_DEFAULTS}  # full screen by default
        else:  # leaving the Deck entry puts back what it changed (issue #112)
            new_settings, leave_ini = preset_share.leave_deck(self.settings, old_ini, tlg_run.DEFAULT_SETTINGS)
            values = {**leave_ini, **values}
        tlg_run.update_ini(ini_path, values)
        self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
        self.settings.update(new_settings)
        tlg_run.save_settings(self.settings)
        for key, value in new_settings.items():
            if key not in self.combo_boxes:
                continue
            box, choices = self.combo_boxes[key]
            if value in choices:
                box.current(choices.index(value))
        flags = self.settings.get('debug_flags') or {}
        for name in preset_share.DECK_FLAGS:  # the Deck pair's boxes on the Debug page
            holder = getattr(self, 'flag_boxes', {}).get(name)
            if holder is not None:
                holder[1].set(bool(flags.get(name)))
        if new_settings:
            self.refresh_status()
        if self.settings.get('renderer', 'vulkan') != old_renderer:
            self.renderer_changed()  # greys or ungreys the other renderer's rows
        self.reload_ini()
        self.refresh_preset()

    def filters_changed(self):
        values = {'color_adjust': int(self.ini_vars['color_adjust'].get()),
                  'sharpen': int(self.sharpen_var.get())}
        current_ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')
        # Only a pick in the row itself: while it shows Off for another reason (30 FPS, no DLSS
        # frame generation on this card) tlg.ini keeps the stored choice.
        modes = fg_modes_for(self.settings, current_ini)
        picked = modes[self.fg_box.current()] if 0 <= self.fg_box.current() < len(modes) else 0
        if not fg_blocked(self.settings, current_ini) and picked != fg_shown(self.settings, current_ini):
            values['frame_generation'] = picked
        # both renderers alike (owner 12-26): the Arico Engine upscales too (work issue 188)
        preset, upscaler = video_choice(self.video_state, self.method_box.current(), self.quality_box.current(),
                                        self.aa_box.current())
        # XeSS is Windows only: off Windows the pick is refused (the in-game menu greys it out;
        # a Tk list cannot grey one entry), the rows go back and the note says why.
        refused = upscaler == 'xess' and sys.platform != 'win32'
        if refused:
            preset, upscaler = self.video_state
        self.show_video_rows(preset, upscaler)
        self.update_aa_note(current_ini)
        if refused:
            self.aa_note.configure(text=self.t('aa_no_xess'))
            self.aa_note.grid()
        # The file is only written further down: show the click, not the old file value (issue #150).
        self.update_strength({**current_ini, 'sharpen': str(values['sharpen'])})
        # tlg.ini dlaa: anti-aliasing or upscaling by something else than the game's own.
        values.update(upscaler='off' if upscaler == 'none' else upscaler, aa_row=1, preset=preset,
                      dlaa=int(upscaler not in ('off', 'none')), game_smaa=int(upscaler != 'none'))
        for key, (low, high) in COLOR_RANGES.items():
            try:
                value = min(max(float(self.ini_vars[key].get().replace(',', '.')), low), high)
            except ValueError:
                continue  # while typing
            values[key] = f'{value:.2f}'
        tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
        tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', values)
        self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
        self.refresh_preset()

    def combo(self, parent, row, key, values, label, on_change=None):
        ttk.Label(parent, text=self.t(key)).grid(row=row, column=0, sticky='w')
        names = [label(v) for v in values]
        box = ttk.Combobox(parent, values=names, state='readonly', width=28)
        current = self.settings.get(key, values[0])
        box.current(values.index(current) if current in values else 0)
        box.grid(row=row, column=1, sticky='w', padx=6, pady=2)
        self.__dict__.setdefault('combo_boxes', {})[key] = (box, values)

        def picked(_):
            self.settings[key] = values[box.current()]
            tlg_run.save_settings(self.settings)
            if on_change:
                on_change()
            else:
                self.refresh_status()
        box.bind('<<ComboboxSelected>>', picked)
        return box

    # -- game language (depends on the loaded CUSA) ---------------------------------------------
    def build_ui_language(self, parent, row):
        """Launcher + in-game menu language: Automatic, English and every pack found (langpack.py)."""
        packs = langpack.available()
        values = list(packs) + ['auto']
        current = self.settings.get('ui_language', 'en')
        if current not in values:   # a pack that was removed, or an old en_US / pt_BR setting
            values.append(current)

        def label(code):
            if code == 'auto':
                return f"{self.t('auto')}: {packs.get(langpack.resolve('auto'), ('English',))[0]}"
            return packs[code][0] if code in packs else f'{code} (not installed: English)'

        def changed():
            langpack.apply(langpack.resolve(self.settings.get('ui_language', 'en')))
            self.root.after_idle(self.build)
        self.combo(parent, row, 'ui_language', values, label, on_change=changed)
        help_mark(parent, self.t('ui_language_hint')).grid(row=row, column=2, sticky='w', padx=(4, 0))

    def build_game_language(self, parent):
        """Game language: the ones the loaded CUSA ships (by its title id), US by default."""
        ttk.Label(parent, text=self.t('game_language')).grid(row=0, column=0, sticky='w')
        self.game_lang_box = ttk.Combobox(parent, state='readonly', width=28)
        self.game_lang_box.grid(row=0, column=1, sticky='w', padx=6, pady=2)
        self.game_lang_box.bind('<<ComboboxSelected>>', self.picked_language)
        self.refresh_language_choices()

    def picked_language(self, _=None):
        values = self.game_lang_values
        self.settings['game_language'] = values[self.game_lang_box.current()]
        tlg_run.save_settings(self.settings)
        self.refresh_status()

    def refresh_language_choices(self):
        """Reload the combo for the game folder: another CUSA ships another set of languages."""
        if getattr(self, 'game_lang_box', None) is None:
            return
        values = [key for key in tlg_run.game_language_choices(self.settings) if key != 'auto']
        self.game_lang_values = values
        self.game_lang_box.configure(values=[GAME_LANGUAGE_NAMES.get(v, v) for v in values])
        current = self.settings.get('game_language')
        if current not in values:
            current = tlg_run.default_language(self.settings.get('game_dir'))
        if current not in values:
            current = values[0]
        self.game_lang_box.current(values.index(current))
        if current != self.settings.get('game_language'):
            self.settings['game_language'] = current
            tlg_run.save_settings(self.settings)

    def controller_dialog(self):
        self.show_page('controls')

    def remap_dialog(self):
        self.controls_tabs.select(1)
        self.show_page('controls')

    def build_remap(self, frame, win):
        """PS4 button -> keys and mouse buttons (tlg.ini key_map through tlg_run.launch)."""
        mapping = dict(self.settings.get('key_map') or {})
        entries = {}
        half = (len(PS4_BUTTONS) + 1) // 2
        for column in (0, 4):
            ttk.Label(frame, text=self.t('button'), font=('TkDefaultFont', 9, 'bold')).grid(row=0, column=column, sticky='w')
            ttk.Label(frame, text=self.t('keys'), font=('TkDefaultFont', 9, 'bold')).grid(row=0, column=column + 1, sticky='w')
            ttk.Label(frame, text=self.t('default'), font=('TkDefaultFont', 9, 'bold')).grid(row=0, column=column + 3, sticky='w')

        def save(*_):
            self.settings['key_map'] = {b: e.get().strip() for b, e in entries.items() if e.get().strip()}
            tlg_run.save_settings(self.settings)

        windowing = win.tk.call('tk', 'windowingsystem')
        # The click that set a mouse button often lands on a Set button: its release would
        # start a new capture right away, so a release that soon after a capture is ignored.
        captured = {'at': 0.0}
        # win is a page (a frame) of the main window: keys reach it through its focus, but a click
        # goes to the widget under the pointer, whose bindings name the main window and not the
        # page. So the mouse is listened to on the main window (before the wheel's bind_all).
        top = win.winfo_toplevel()
        mouse_events = ('<ButtonPress>', '<MouseWheel>', '<Shift-MouseWheel>')

        def capture(button, entry, set_button):
            if time.monotonic() - captured['at'] < 0.5:
                return
            set_button.configure(text=self.t('press'))
            win.focus_set()

            def done(name):
                win.unbind('<KeyPress>')
                for sequence in mouse_events:
                    top.unbind(sequence)
                captured['at'] = time.monotonic()
                set_button.configure(text=self.t('set'))
                if name:
                    entry.delete(0, 'end')
                    entry.insert(0, name)
                    save()

            def key(event):
                if event.keysym == 'Escape':
                    done(None)
                else:
                    done(sdl_key_name(event.keysym, event.keycode))
                return 'break'

            def mouse(event):
                name = sdl_mouse_name(event.num, windowing, tk.TkVersion)
                if name:  # an unknown button keeps waiting
                    done(name)
                return 'break'

            def wheel(event, horizontal=False):
                name = sdl_wheel_name(event.delta, horizontal)
                if name:
                    done(name)
                return 'break'

            def listen():
                win.bind('<KeyPress>', key)
                top.bind('<ButtonPress>', mouse)
                top.bind('<MouseWheel>', wheel)
                top.bind('<Shift-MouseWheel>', lambda event: wheel(event, True))
            win.after(150, listen)

        for index, (button, name, action) in enumerate(PS4_BUTTONS):
            row, column = index % half + 1, 0 if index < half else 4
            label = name if not action else f'{name} — {action}'
            ttk.Label(frame, text=label).grid(row=row, column=column, sticky='w', padx=(0, 6), pady=1)
            entry = ttk.Entry(frame, width=20)
            entry.insert(0, mapping.get(button, ''))
            entry.grid(row=row, column=column + 1, sticky='ew', pady=1)
            entry.bind('<FocusOut>', save)
            entry.bind('<Return>', save)
            entries[button] = entry
            set_button = ttk.Button(frame, text=self.t('set'), width=10)
            set_button.configure(command=lambda b=button, e=entry, s=set_button: capture(b, e, s))
            set_button.grid(row=row, column=column + 2, padx=4, pady=1)
            ttk.Label(frame, text=tlg_run.DEFAULT_KEYS[button], foreground='#888').grid(
                row=row, column=column + 3, sticky='w', padx=(0, 18))
        bottom = ttk.Frame(frame)
        bottom.grid(row=half + 2, column=0, columnspan=8, sticky='ew', pady=(10, 0))

        def reset():
            for entry in entries.values():
                entry.delete(0, 'end')
            save()
        ttk.Button(bottom, text=self.t('reset'), command=reset).pack(side='left')

    def mods_dialog(self):
        """Mods/cheats (shadPS4/GoldHEN XML in tlg_run.mods_dir()); toggles write mods.json
        through tlg_run.set_mod_enabled. Nothing here is on unless the player turns it on."""
        if getattr(self, 'mods_window', None) and self.mods_window.winfo_exists():
            self.mods_window.lift()
            return
        win = self.mods_window = Page(self, 'mods')
        win.title(self.t('mods_title'), self.t('mods_hint'))
        # The whole page scrolls (#103): the built-in extras alone are taller than a small window,
        # so the cheat list no longer scrolls on its own in whatever height was left over.
        frame = scroll_area(win)
        self.show_page('mods')
        self.build_drool(frame)  # built-in mods (tlg.ini, live in game) above the cheat files
        ttk.Label(frame, text=self.t('mods_warning'), foreground='#d07060', wraplength=900, justify='left').pack(
            anchor='w', pady=(4, 8))

        rows = ttk.Frame(frame)
        rows.pack(fill='x', anchor='w')

        def toggle(key, var):
            tlg_run.set_mod_enabled(key, var.get())

        def populate():
            for child in rows.winfo_children():
                child.destroy()
            try:
                mods = tlg_run.list_mods(self.settings)
            except Exception as error:  # a malformed XML file is reported, never crashes the launcher
                mods = []
                ttk.Label(rows, text=str(error), foreground='#a33').pack(anchor='w')
            if not mods:
                ttk.Label(rows, text=self.t('mods_empty'), foreground=DIM).pack(anchor='w', pady=8)
            for key, name, note, enabled in mods:
                row = ttk.Frame(rows)
                row.pack(fill='x', anchor='w', pady=2)
                var = tk.BooleanVar(value=enabled)
                ttk.Checkbutton(row, text=name or key, variable=var,
                                command=lambda k=key, v=var: toggle(k, v)).pack(anchor='w')
                if note:
                    ttk.Label(row, text=note, foreground=DIM, wraplength=480, justify='left').pack(
                        anchor='w', padx=(22, 0))
        populate()

        bottom = ttk.Frame(frame)
        bottom.pack(fill='x', pady=(10, 0))
        ttk.Button(bottom, text=self.t('mods_folder'), command=lambda: self.open(tlg_run.mods_dir())).pack(side='left')
        ttk.Button(bottom, text=self.t('mods_refresh'), command=populate).pack(side='left', padx=6)

    def graphics_dialog(self):
        self.show_page('graphics')

    def build_graphics(self):
        """Graphics: preset, texture pack and image filters | HDR, shadows, grass and textures on
        top; the game's effect strengths below. All tlg.ini, applied at once (the in-game menu's, Insert)."""
        frame = self.graphics_body
        frame.columnconfigure((0, 1), weight=1, uniform='cols')
        ini = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini')

        def number(key, default):
            try:
                return int(ini.get(key, default))
            except ValueError:
                return default

        def write(values):
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', values)
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload
            self.refresh_preset()

        # Each "?" starts with the row's default and, where known, its value on PS4 (same as the
        # in-game menu). It sits at the end of the row above (the setting's own row).
        def hint(parent, row, key, default, ps4=None):
            marks = self.t('mark_default', value=default) + ('' if ps4 is None else f' · PS4: {ps4}')
            help_mark(parent, marks + '\n\n' + self.t(key)).grid(row=row - 1, column=4, sticky='w', padx=(4, 0), pady=2)

        on_off = lambda on: self.t('mark_on' if on else 'mark_off')
        image = section(frame, self.t('image'), self.t('filters'))
        image.grid(row=0, column=0, sticky='nsew', padx=(0, 8), pady=(0, 8))
        image.columnconfigure(1, weight=1)
        self.build_preset(image, 0)
        self.build_filters(image, 10)

        scene = section(frame, self.t('scene_section'))
        scene.grid(row=0, column=1, sticky='nsew', padx=(8, 0), pady=(0, 8))
        scene.columnconfigure(1, weight=1)
        ttk.Label(scene, text=self.t('shadow_scale')).grid(row=3, column=0, sticky='w')
        shadow = ttk.Combobox(scene, values=[self.t('shadow_low'), self.t('shadow_game'), self.t('shadow_high')], state='readonly', width=18)
        scale = number('shadow_scale', 1)
        shadow.current(2 if scale >= 2 else 0 if scale == 0 else 1)
        shadow.grid(row=3, column=1, sticky='w', padx=6, pady=2)
        shadow.bind('<<ComboboxSelected>>', lambda _: write({'shadow_scale': SHADOW_SCALES[shadow.current()]}))
        hint(scene, 4, 'shadow_hint', self.t('shadow_game'), self.t('shadow_game'))
        grass = tk.BooleanVar(value=number('grass_smooth', 1) != 0)
        ttk.Checkbutton(scene, text=self.t('grass_smooth'), variable=grass,
                        command=lambda: write({'grass_smooth': int(grass.get())})).grid(
            row=5, column=0, columnspan=4, sticky='w')
        hint(scene, 6, 'grass_hint', on_off(True), on_off(False))
        lite = tk.BooleanVar(value=number('shadow_lite', 0) != 0)
        ttk.Checkbutton(scene, text=self.t('shadow_lite'), variable=lite,
                        command=lambda: write({'shadow_lite': int(lite.get())})).grid(
            row=7, column=0, columnspan=4, sticky='w')
        hint(scene, 8, 'shadow_lite_hint', on_off(False), on_off(False))
        stagger = tk.BooleanVar(value=number('shadow_stagger', 0) != 0)
        ttk.Checkbutton(scene, text=self.t('shadow_stagger'), variable=stagger,
                        command=lambda: write({'shadow_stagger': int(stagger.get())})).grid(
            row=9, column=0, columnspan=4, sticky='w')
        hint(scene, 10, 'shadow_stagger_hint', on_off(False), on_off(False))
        # Textures (the in-game menu's Image tab): LOD bias, anisotropic filtering.
        row = 11
        ttk.Separator(scene).grid(row=row, column=0, columnspan=5, sticky='ew', pady=(8, 4))
        ttk.Label(scene, text=self.t('textures'), foreground=MUTED).grid(row=row + 1, column=0, columnspan=4, sticky='w')
        bias_text = lambda quarters: f'{quarters * 0.25:+.2f}'
        ttk.Label(scene, text=self.t('lod_bias')).grid(row=row + 2, column=0, sticky='w')
        bias = min(max(number('lod_bias', LOD_BIAS_DEFAULT), -12), 4)
        bias_shown = ttk.Label(scene, text=bias_text(bias), width=5)
        bias_shown.grid(row=row + 2, column=2, sticky='e')

        def bias_moved(raw, current={'value': bias}):
            step = int(round(float(raw)))
            bias_shown.configure(text=bias_text(step))
            if step != current['value']:
                current['value'] = step
                write({'lod_bias': step})

        bias_slider = ttk.Scale(scene, from_=-12, to=4, value=bias, length=160, command=bias_moved)
        bias_slider.grid(row=row + 2, column=1, sticky='ew', padx=6)
        buttons = ttk.Frame(scene)
        buttons.grid(row=row + 2, column=3, sticky='e')
        for text, value in ((self.t('mark_default_button'), LOD_BIAS_DEFAULT), ('PS4', 0)):
            ttk.Button(buttons, text=text, width=len(text) + 2,
                       command=lambda value=value: (bias_slider.set(value), bias_moved(value))).pack(side='left', padx=(2, 0))
        hint(scene, row + 3, 'lod_bias_hint', bias_text(LOD_BIAS_DEFAULT), bias_text(0))
        ttk.Label(scene, text=self.t('aniso')).grid(row=row + 4, column=0, sticky='w')
        aniso_labels = [self.t('aniso_game'), '2x', '4x', '8x', '16x']
        aniso = ttk.Combobox(scene, values=aniso_labels, state='readonly', width=14)
        level = number('aniso', 16)
        aniso.current(max(i for i, v in enumerate(ANISO_LEVELS) if v <= level) if level > 0 else 0)
        aniso.grid(row=row + 4, column=1, sticky='w', padx=6, pady=2)
        aniso.bind('<<ComboboxSelected>>', lambda _: write({'aniso': ANISO_LEVELS[aniso.current()]}))
        hint(scene, row + 5, 'aniso_hint', '16x', aniso_labels[0])
        self.theirs(shadow, bias_slider, aniso, *buttons.winfo_children())
        self.apply_renderer()

        # The game's effects, in two columns below.
        effects = section(frame, self.t('effects'))
        effects.grid(row=1, column=0, columnspan=2, sticky='ew')
        effects.columnconfigure((0, 1), weight=1, uniform='fx')
        columns = ttk.Frame(effects), ttk.Frame(effects)
        for index, column in enumerate(columns):
            column.grid(row=0, column=index, sticky='nsew', padx=(0, 16) if index == 0 else (16, 0))
            column.columnconfigure(1, weight=1)
        half = (len(EFFECTS) + 1) // 2
        sliders = {}
        for index, (key, (default, low, high, *unit)) in enumerate(EFFECTS.items()):
            unit = unit[0] if unit else '%'
            parent = columns[0 if index < half else 1]
            row = 1 + index % half * 2
            value = min(max(number(key, default), low), high)
            ttk.Label(parent, text=self.t('effect_' + key)).grid(row=row, column=0, sticky='w')
            shown = ttk.Label(parent, text=f'{value}{unit}', width=5)
            shown.grid(row=row, column=2, sticky='e')

            def moved(raw, key=key, shown=shown, unit=unit, current={'value': value}):
                step = int(round(float(raw) / 5) * 5)  # steps of 5
                shown.configure(text=f'{step}{unit}')
                if step != current['value']:
                    current['value'] = step
                    write({key: step})

            slider = ttk.Scale(parent, from_=low, to=high, value=value, length=160, command=moved)
            slider.grid(row=row, column=1, sticky='ew', padx=6, pady=3)
            sliders[key] = (slider, moved)
            # Default and PS4 buttons, as in the in-game menu (the effects' defaults are as shipped).
            buttons = ttk.Frame(parent)
            buttons.grid(row=row, column=3, sticky='e')
            for text in (self.t('mark_default_button'), 'PS4'):
                ttk.Button(buttons, text=text, width=len(text) + 2,
                           command=lambda slider=slider, moved=moved, default=default: (
                               slider.set(default), moved(default))).pack(side='left', padx=(2, 0))
            hint(parent, row + 1, 'effect_' + key + '_hint', f'{default}{unit}', f'{default}{unit}')

        def reset():
            shadow.current(0)
            grass.set(True)
            lite.set(False)
            stagger.set(False)
            aniso.current(len(ANISO_LEVELS) - 1)
            write({'shadow_scale': 1, 'grass_smooth': 1, 'shadow_lite': 0, 'shadow_stagger': 0, 'aniso': 16, 'texture_pack': 'off'})
            self.refresh_texture_pack()
            bias_slider.set(LOD_BIAS_DEFAULT)
            bias_moved(LOD_BIAS_DEFAULT)
            for key, (slider, moved) in sliders.items():
                slider.set(EFFECTS[key][0])
                moved(EFFECTS[key][0])

        bottom = ttk.Frame(frame)
        bottom.grid(row=2, column=0, columnspan=2, sticky='ew', pady=(10, 0))
        ttk.Button(bottom, text=self.t('reset'), command=reset).pack(side='left')

    def advanced_dialog(self):
        """The GPU readback switches (backports_table.READBACK, the readback mode, the in-game
        readback batch). Each row shows its default and why; graphics presets never set them."""
        if getattr(self, 'advanced_window', None) and self.advanced_window.winfo_exists():
            self.advanced_window.lift()
            return
        win = self.advanced_window = Page(self, 'advanced')
        win.title(self.t('advanced_title'), self.t('advanced_hint'))
        frame = scroll_area(win)
        self.show_page('advanced')
        columns = ttk.Frame(frame), ttk.Frame(frame)
        for index, column in enumerate(columns):
            column.grid(row=1, column=index, sticky='nw', padx=(0 if index == 0 else 10, 0 if index == 1 else 10))
        rows = [0, 0]

        def place(column):
            rows[column] += 2
            return columns[column], rows[column] - 2

        def note(parent, row, what, default, why):
            text = what + '\n\n' + self.t('mark_default', value=default) + ' — ' + why
            help_mark(parent, text).grid(row=row, column=2, sticky='w', padx=(4, 0), pady=3)

        def save(key, value, default):
            # A value equal to the default is not stored, so a later change of the default reaches it.
            if value == default:
                self.settings.pop(key, None)
            else:
                self.settings[key] = value
            tlg_run.save_settings(self.settings)

        resets = []
        # The readback mode (settings.json gpu_readbacks -> TLG_READBACKS).
        parent, row = place(0)
        ttk.Label(parent, text=self.t('gpu_readbacks')).grid(row=row, column=0, sticky='w')
        modes = ('2', '1', '0')
        mode = ttk.Combobox(parent, values=[self.t('readbacks_' + m) for m in modes], state='readonly', width=14)
        current = str(self.settings.get('gpu_readbacks', '2'))
        mode.current(modes.index(current) if current in modes else 0)
        mode.grid(row=row, column=1, sticky='w', padx=6)
        self.theirs(mode)

        def mode_picked():
            self.settings['gpu_readbacks'] = modes[mode.current()]
            tlg_run.save_settings(self.settings)

        mode.bind('<<ComboboxSelected>>', lambda _: mode_picked())
        note(parent, row, self.t('gpu_readbacks_hint'), self.t('readbacks_2'), self.t('gpu_readbacks_why'))
        resets.append(lambda: (mode.current(0), mode_picked()))
        # Start-up switches: on by default in the left column, off in the right one.
        for item in backports_table.READBACK:
            default = item.default == '1'
            parent, row = place(0 if default else 1)
            var = tk.BooleanVar(value=bool(self.settings.get(item.key, default)))

            def toggled(item=item, var=var, default=default):
                save(item.key, var.get(), default)

            readback_box = ttk.Checkbutton(parent, text=item.name, variable=var, command=toggled)
            readback_box.grid(row=row, column=0, columnspan=2, sticky='w')
            self.theirs(readback_box)
            note(parent, row, item.what, self.t('mark_on' if default else 'mark_off'),
                 backports_table.READBACK_WHY[item.id])
            resets.append(lambda var=var, default=default, toggled=toggled: (var.set(default), toggled()))
        # The in-game menu's readback batch (tlg.ini, applies at once).
        batch = next(item for item in backports_table.MENU if item.key == 'readback_batch')
        parent, row = place(1)
        ttk.Label(parent, text=batch.name).grid(row=row, column=0, sticky='w')
        sizes = [choice[0] for choice in batch.choices]
        size = ttk.Combobox(parent, values=[choice[1] for choice in batch.choices], state='readonly', width=24)
        chosen = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini').get('readback_batch', batch.default)
        size.current(sizes.index(chosen) if chosen in sizes else sizes.index(batch.default))
        size.grid(row=row, column=1, sticky='w', padx=6)
        self.theirs(size)
        self.apply_renderer()

        def size_picked():
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'readback_batch': sizes[size.current()]})
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload

        size.bind('<<ComboboxSelected>>', lambda _: size_picked())
        note(parent, row, self.t('readback_batch_hint'), batch.choices[sizes.index(batch.default)][1],
             backports_table.READBACK_WHY[batch.id])
        resets.append(lambda: (size.current(sizes.index(batch.default)), size_picked()))
        # Slow-motion freeze fix (tlg.ini slow_motion, read when a scene loads).
        slow = next(item for item in backports_table.MENU if item.key == 'slow_motion')
        parent, row = place(1)
        ttk.Label(parent, text=slow.name).grid(row=row, column=0, sticky='w')
        slow_values = [choice[0] for choice in slow.choices]
        slow_box = ttk.Combobox(parent, values=[choice[1] for choice in slow.choices], state='readonly',
                                width=28)
        chosen = tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini').get('slow_motion', slow.default)
        slow_box.current(slow_values.index(chosen) if chosen in slow_values else slow_values.index(slow.default))
        slow_box.grid(row=row, column=1, sticky='w', padx=6)

        def slow_picked():
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'slow_motion': slow_values[slow_box.current()]})
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload

        slow_box.bind('<<ComboboxSelected>>', lambda _: slow_picked())
        help_mark(parent, slow.what).grid(row=row, column=2, sticky='w', padx=(4, 0), pady=3)
        resets.append(lambda: (slow_box.current(slow_values.index(slow.default)), slow_picked()))
        # Build shaders ahead (tlg.ini shader_prebuild, read at start), next to Clear shader cache below.
        prebuild = next(item for item in backports_table.MENU if item.key == 'shader_prebuild')
        parent, row = place(0)
        prebuild_var = tk.BooleanVar(
            value=tlg_run.read_ini(tlg_run.USER_DIR / 'tlg.ini').get('shader_prebuild', prebuild.default) != '0')

        def prebuild_toggled():
            tlg_run.USER_DIR.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(tlg_run.USER_DIR / 'tlg.ini', {'shader_prebuild': '1' if prebuild_var.get() else '0'})
            self.ini_stamp = self.ini_files_stamp()  # our own write: nothing to reload

        prebuild_box = ttk.Checkbutton(parent, text=prebuild.name, variable=prebuild_var, command=prebuild_toggled)
        prebuild_box.grid(row=row, column=0, columnspan=2, sticky='w')
        help_mark(parent, prebuild.what, prebuild_box).grid(row=row, column=2, sticky='w', padx=(4, 0), pady=3)
        resets.append(lambda: (prebuild_var.set(prebuild.default == '1'), prebuild_toggled()))
        # The memory test switches moved to Debug > Flags (2026-11-12).
        bottom = ttk.Frame(frame)
        bottom.grid(row=2, column=0, columnspan=2, sticky='ew', pady=(10, 0))
        ttk.Button(bottom, text=self.t('reset'), command=lambda: [reset() for reset in resets]).pack(side='left')
        # The home screen's cache link, also here where a stuck start is looked into.
        ttk.Button(bottom, text=self.t('clear_cache'), command=self.clear_cache).pack(side='left', padx=(10, 0))

    def hint(self, parent, row, column, key):
        """A small question mark in that cell; the text shows on the mark and on the row's name."""
        self.hint_mark(parent, key, *parent.grid_slaves(row=row, column=0)).grid(row=row, column=column, sticky='w', padx=(4, 0))

    def hint_mark(self, parent, key, *also):
        return help_mark(parent, self.t(key), *also)

    def check(self, parent, row, key):
        var = tk.BooleanVar(value=bool(self.settings[key]))
        self.vars[key] = var
        ttk.Checkbutton(parent, text=self.t(key), variable=var, command=self.changed).grid(
            row=row, column=0, columnspan=3, sticky='w', pady=2)

    # -- actions ----------------------------------------------------------------------------
    def changed(self):
        for key, var in self.vars.items():
            try:
                self.settings[key] = var.get()
            except tk.TclError:
                pass  # spinbox while typing
        tlg_run.save_settings(self.settings)
        if hasattr(self, 'debug_logging_var'):
            self.debug_logging_var.set(bool(self.settings.get('debug_logging')))
            self.sync_log_flags()
        self.refresh_language_choices()
        self.refresh_status()

    def refresh_status(self):
        problems = tlg_run.check_game(self.settings['game_dir'])
        if problems:
            text = '; '.join(self.t('not_built') if k == 'not_built'
                             else self.t('old_version', version=d) if k == 'old_version'
                             else self.t('game_code') if k == 'game_code'
                             else self.t('fps_unsupported') if k == 'fps_unsupported'
                             else self.t('untested_disc', serial=d) if k == 'untested_disc'
                             else f"{self.t('missing')}: {d}" for k, d in problems)
        else:
            text = self.t('ready')
        self.status.configure(text=text)
        self.play_button.configure(state='disabled' if tlg_run.blocking(problems) or self.process else 'normal')
        self.cache_button.configure(state='disabled' if self.process else 'normal')
        self.refresh_home()

    def browse(self, key):
        path = filedialog.askdirectory(initialdir=self.vars[key].get() or str(Path.home()))
        if path:
            self.vars[key].set(path)

    def browse_zar(self):
        current = self.vars['game_dir'].get()
        path = filedialog.askopenfilename(initialdir=str(Path(current).parent) if current else str(Path.home()),
                                          filetypes=[('ZArchive', '*.zar'), ('*', '*')])
        if path:
            self.vars['game_dir'].set(path)

    def pack_zar(self):
        folder = self.vars['game_dir'].get()
        if not folder or not Path(folder).is_dir():
            messagebox.showinfo(TITLE, self.t('pack_zar_need_folder'))
            return
        path = filedialog.asksaveasfilename(initialdir=str(Path(folder).parent), initialfile=Path(folder).name + '.zar',
                                            defaultextension='.zar', filetypes=[('ZArchive', '*.zar')])
        if not path:
            return

        def show(text):
            self.root.after(0, lambda: self.status.configure(text=text))

        def work():
            try:
                game_image.pack(folder, path, lambda line: show(self.t('pack_zar_running', line=line)))
            except Exception as error:
                # Python deletes `error` when this block ends, so the delayed callback gets the text.
                message = str(error)
                self.root.after(0, lambda: messagebox.showerror(TITLE, self.t('pack_zar_failed', error=message)))
                return
            self.root.after(0, lambda: (self.vars['game_dir'].set(path),
                                        messagebox.showinfo(TITLE, self.t('pack_zar_done', path=path))))
        threading.Thread(target=work, daemon=True).start()

    def open(self, path):
        Path(path).mkdir(parents=True, exist_ok=True)
        tlg_run.open_external(path)

    def clear_cache(self):
        """Clear shader cache: asks first, never while the game runs; shows how much was freed."""
        if self.process:
            messagebox.showinfo(TITLE, self.t('already'))
            return
        size = tlg_run.shader_cache_size(self.settings)
        if not size:
            messagebox.showinfo(self.t('clear_cache'), self.t('clear_cache_empty'))
            return
        if not messagebox.askyesno(self.t('clear_cache'),
                                   self.t('clear_cache_ask', size=tlg_run.shader_cache.human_size(size))):
            return
        try:
            freed, failures = tlg_run.clear_shader_cache(self.settings)
        except Exception as error:  # shown to the user, the launcher keeps running
            messagebox.showerror(self.t('error'), str(error))
            return
        freed = tlg_run.shader_cache.human_size(freed)
        if failures:
            message = self.t('clear_cache_failed', size=freed, count=len(failures))
            messagebox.showwarning(self.t('clear_cache'), message)
        else:
            message = self.t('clear_cache_done', size=freed)
            messagebox.showinfo(self.t('clear_cache'), message)
        self.append(message)

    def append(self, line, keep=True):
        if keep:   # kept for the rebuild on a language change
            self.log_lines = (getattr(self, 'log_lines', []) + [line])[-2000:]
        self.log.configure(state='normal')
        self.log.insert('end', line if line.endswith('\n') else line + '\n')
        if int(self.log.index('end-1c').split('.')[0]) > 2000:
            self.log.delete('1.0', '500.0')
        self.log.see('end')
        self.log.configure(state='disabled')

    def recover_practice(self):
        """A practice start (Start at...) whose saves were never put back: the launcher or the PC
        stopped while the game ran. Puts them back now, unless the game is still running."""
        data = tlg_run.user_dir()
        if not practice_save.active(data) or tlg_run.game_running():
            return
        try:
            practice_save.end(data)
            self.append(self.t('start_restored'))
        except OSError as error:
            self.append(self.t('start_restore_failed', error=error, path=data / practice_save.COPY))

    def has_save(self):
        folder = tlg_run.user_dir() / 'savedata'
        return folder.is_dir() and any(p.is_file() for p in folder.rglob('*'))

    def start_dialog(self):
        """Start at a point (practice): the stage and start point lists come from start_points.py
        (tools/scene-check/start_points_gen.py); the game jumps there (TLG_START_POINT, tlg_lua.cpp)."""
        if getattr(self, 'start_window', None) and self.start_window.winfo_exists():
            self.start_window.lift()
            return
        win = self.start_window = Page(self, 'start')
        win.title(self.t('start_title'), self.t('start_hint'))
        frame = scroll_area(win)
        stages = list(dict.fromkeys(stage for stage, _ in start_points.POINTS))
        ttk.Label(frame, text=self.t('start_stage')).grid(row=0, column=0, sticky='w', pady=4)
        stage_box = ttk.Combobox(frame, values=stages, state='readonly', width=32)
        stage_box.grid(row=0, column=1, sticky='w', padx=6, pady=4)
        ttk.Label(frame, text=self.t('start_point')).grid(row=1, column=0, sticky='w', pady=4)
        point_box = ttk.Combobox(frame, state='readonly', width=32)
        point_box.grid(row=1, column=1, sticky='w', padx=6, pady=4)
        last = str(self.settings.get('start_point', '')).split(':')

        def stage_picked(area=None):
            areas = [a for s, a in start_points.POINTS if s == stage_box.get()]
            point_box.configure(values=areas)
            point_box.current(areas.index(area) if area in areas else 0)

        stage_box.current(stages.index(last[0]) if last[0] in stages else 0)
        stage_picked(last[1] if len(last) > 1 else None)
        stage_box.bind('<<ComboboxSelected>>', lambda _: stage_picked())

        def go():
            if not self.play_ready():
                return
            point = f'{stage_box.get()}:{point_box.get()}'
            self.settings['start_point'] = point
            tlg_run.save_settings(self.settings)
            self.play(point)

        button = ttk.Button(frame, text=self.t('start_go'), command=go)
        button.grid(row=2, column=1, sticky='w', padx=6, pady=(10, 0))
        note = ttk.Label(frame, foreground=MUTED, wraplength=520, justify='left')
        note.grid(row=3, column=0, columnspan=2, sticky='w', pady=(10, 0))
        if self.has_save():
            note.configure(text=self.t('start_note'))
        else:
            note.configure(text=self.t('start_no_save'))
            button.state(['disabled'])
        self.show_page('start')

    def play(self, point=None):
        """point 'stage:area' = a practice start (Start at...): saves copied before, put back after."""
        window = getattr(self, 'bench_window', None)
        if window and window.running:
            messagebox.showinfo(TITLE, self.t('bench_busy'))
            return
        if self.process:
            messagebox.showinfo(TITLE, self.t('already'))
            return
        self.changed()
        self.append(self.t('preparing'))
        self.play_button.configure(state='disabled')
        self.cache_button.configure(state='disabled')
        self.stop_music()
        self.stop_track()
        threading.Thread(target=self.run_game, args=(point,), daemon=True).start()

    def end_practice(self):
        try:
            if practice_save.end(tlg_run.user_dir()):
                self.lines.put(self.t('start_restored'))
        except OSError as error:
            self.lines.put(('error', self.t('start_restore_failed', error=error,
                                            path=tlg_run.user_dir() / practice_save.COPY)))

    def run_game(self, point=None):
        self.practice = bool(point)
        try:
            tlg_run.prepare(self.settings, log=lambda line: self.lines.put(line))
            header = [f'Frame rate: requested {tlg_run.frame_rate(self.settings)}, '
                      f'applied {tlg_run.applied_frame_rate}']
            if point:
                practice_save.begin(tlg_run.user_dir(), point)   # raises: the game does not start
                self.lines.put(self.t('start_starting', point=point))
            self.process, log = tlg_run.launch(self.settings, header=header,
                                               extra_env={'TLG_START_POINT': point} if point else None)
        except Exception as error:  # shown to the user, the launcher keeps running
            if point:
                self.end_practice()
            self.practice = False
            self.lines.put(('error', self.t('game_file_wrong', detail=error)
                            if isinstance(error, tlg_run.GameFileError) else str(error)))
            return
        self.lines.put(f"{self.t('running')} {log}")
        tail = logtail.LogTail(log)
        while True:   # the game writes its own log file; this only follows it
            done = self.process.poll() is not None
            for line in tail.poll(final=done):
                self.lines.put(line)
            if done:
                break
            time.sleep(0.2)
        code = self.process.wait()
        if self.practice:
            self.practice = False
            self.end_practice()
        self.process = None
        self.lines.put(('ended', code))

    def pump(self):
        try:
            while True:
                item = self.lines.get_nowait()
                if isinstance(item, tuple):
                    kind, value = item
                    if kind == 'error':
                        messagebox.showerror(self.t('error'), value)
                    else:
                        message = self.t('ended' if value in (0, -15) else
                                         {24: 'crashed_memory', 25: 'crashed_device',
                                          26: 'crashed_game'}.get(value, 'crashed'), code=value)
                        self.append(message)
                        if value not in (0, -15):
                            messagebox.showwarning(TITLE, message)
                    self.refresh_status()
                else:
                    self.append(item)
        except queue.Empty:
            pass
        self.root.after(100, self.pump)

    def music_tick(self):
        """Every five seconds: the menu tune starts again once the game or a benchmark run has closed."""
        self.sync_music()
        self.root.after(5000, self.music_tick)

    def quit(self):
        # Clicked from the sidebar: destroying the window inside its own click handler leaves Tk
        # finishing that click on freed memory ("alloc: invalid block"), so close just after.
        self.root.after(50, self.close)

    def report_issue(self):
        # Upstream's report (report.py, @HayatoG): system + GPU, a summary of the newest log and the
        # known problems for this GPU, user names removed. The issue form opens filled in; the full
        # report + redacted log go in a .zip in the logs folder (opened) to attach.
        import threading
        import report
        import savemanager
        self.status.configure(text=self.t('report_busy'))

        def work():
            names = report.own_names()
            logs = report.list_logs(tlg_run.LOG_DIR)
            log_text, log_name = (report.read_log(logs[0])[0], logs[0].name) if logs else (None, '')
            try:
                info = report.gather((tlg_run.PORT_DIR, tlg_run.REPO_DIR), tlg_run.LOG_DIR,
                                     self.settings.get('game_dir', ''), savemanager.read_sfo,
                                     {'cpu': lambda: report.cpu_info(lambda: tlg_run.cpu_missing_sets(lambda line: None))})
            except Exception:   # the report still goes out, with fewer rows
                info = None
            rows = report.hardware_rows(info, self.t) if info else []
            summary = report.summary_lines(report.summarize_log(log_text), self.t) if log_text else []
            gpu = info.get('gpu') if info else None
            known = report.known_for(report.load_known_issues(), gpu)
            for k in known:
                k['title'] = k['title']['en']
            full = report.redact(report.markdown_report(rows, summary, log_name, known, '', self.t), names)[0]
            short = report.redact(report.short_report(rows, summary, self.t), names)[0]
            title = self.t('rep_issue_title', gpu=gpu['name'] if gpu else self.t('rep_unknown'))
            url = report.issue_url(title, full, short)[0]
            zip_name = 'report-' + time.strftime('%Y%m%d-%H%M%S') + '.zip'
            clean_log = report.redact(log_text, names)[0] if log_text else None
            try:   # is this disc the same game as the tested US/EU ones (#105); checksums only
                import disc_check
                disc_text = report.redact(disc_check.report(self.settings.get('game_dir', '')), names)[0] \
                    if self.settings.get('game_dir') else None
            except Exception:
                disc_text = None
            if not report.leftover_home_paths((clean_log or '') + full + (disc_text or ''), names):   # never save a leak
                try:
                    report.write_zip(tlg_run.LOG_DIR / zip_name, full, clean_log, log_name, disc_text)
                except OSError:
                    pass
            self.root.after(0, lambda: (self.open(tlg_run.LOG_DIR), tlg_run.open_external(url),
                                        self.status.configure(text=self.t('report_done', zip=zip_name))))
        threading.Thread(target=work, daemon=True).start()

    def check_disc(self):
        """Debug > Check game disc (disc_check.py, #105): checksums of the game files compared with
        the tested US/EU discs, saved as a text file in the logs folder (opened) for the player to
        send. No game content and no folder names in it."""
        import threading
        import disc_check
        import report
        game_dir = self.settings.get('game_dir', '')
        if not game_dir:
            messagebox.showwarning(TITLE, self.t('disc_check_no_game'))
            return
        self.status.configure(text=self.t('disc_check_busy'))

        def work():
            try:
                text = report.redact(disc_check.report(game_dir), report.own_names())[0]
                title = disc_check.disc(game_dir)[0] or 'unknown'
                name = f'disc-check-{title}-' + time.strftime('%Y%m%d-%H%M%S') + '.txt'
                tlg_run.LOG_DIR.mkdir(parents=True, exist_ok=True)
                (tlg_run.LOG_DIR / name).write_text(text, encoding='utf-8')
            except Exception as error:   # shown, never a silent failure
                message = str(error)
                self.root.after(0, lambda: (self.status.configure(text=''),
                                            messagebox.showerror(self.t('error'), message)))
                return
            self.root.after(0, lambda: (self.status.configure(text=self.t('disc_check_done', file=name)),
                                        self.show_disc_check(text, tlg_run.LOG_DIR / name)))
        threading.Thread(target=work, daemon=True).start()

    def show_disc_check(self, text, path):
        """The disc check in a window: selectable text, Copy (clipboard) and Open file."""
        win = tk.Toplevel(self.root)
        win.title(self.t('disc_check'))
        win.configure(background=BG)
        win.transient(self.root)
        body = tk.Text(win, wrap='none', font='TkFixedFont', width=96, height=30, background=FIELD,
                       foreground=TEXT_COLOR, insertbackground=TEXT_COLOR, highlightthickness=0, relief='flat')
        body.insert('1.0', text)
        body.configure(state='disabled')   # read-only, still selectable
        scroll = ttk.Scrollbar(win, command=body.yview)
        body.configure(yscrollcommand=scroll.set)
        buttons = ttk.Frame(win, padding=(12, 8))
        buttons.pack(side='bottom', fill='x')
        scroll.pack(side='right', fill='y', pady=(12, 0))
        body.pack(fill='both', expand=True, padx=(12, 0), pady=(12, 0))
        note = ttk.Label(buttons, text='')
        note.pack(side='left')

        def copy():
            self.root.clipboard_clear()
            self.root.clipboard_append(text)
            note.configure(text=self.t('disc_check_copied'))

        def closed(event):
            # The 'saved as' line has done its job once the window is gone (issue #114: it stayed
            # in the status line until a restart). Left alone if something newer replaced it.
            if event.widget is win and self.status.winfo_exists() and \
                    self.status.cget('text') == self.t('disc_check_done', file=path.name):
                self.status.configure(text='')
                self.refresh_home()
        win.bind('<Destroy>', closed)
        ttk.Button(buttons, text=self.t('close'), command=win.destroy).pack(side='right')
        ttk.Button(buttons, text=self.t('disc_check_open'), command=lambda: tlg_run.open_external(path)).pack(
            side='right', padx=(0, 6))
        ttk.Button(buttons, text=self.t('disc_check_copy'), command=copy).pack(side='right', padx=(0, 6))

    def copy_command(self):
        self.root.clipboard_clear()
        self.root.clipboard_append(tlg_run.play_command())
        self.home.itemconfig(self.home_items['status'], text=self.t('copy_command'))
        # Back to the normal status line after a few seconds (issue #114).
        if getattr(self, 'copy_note_timer', None):
            self.root.after_cancel(self.copy_note_timer)
        self.copy_note_timer = self.root.after(8000, self.end_copy_note)

    def end_copy_note(self):
        self.copy_note_timer = None
        item = self.home_items.get('status') if getattr(self, 'home_items', None) else None
        try:
            if item and self.home.itemcget(item, 'text') == self.t('copy_command'):
                self.refresh_home()
        except tk.TclError:   # page redrawn or closed meanwhile: nothing to put back
            pass

    def toggle_music(self, item):
        on = not self.settings.get('menu_music', True)
        self.settings['menu_music'] = on
        tlg_run.save_settings(self.settings)
        self.home.itemconfig(item, text=self.t('home_music_on' if on else 'home_music_off'))
        self.sync_music()

    def sync_music(self):
        """The game's menu tune plays while the launcher is open and the game is not running, as
        in shadPS4's game list (which plays the same file, sce_sys/snd0.at9)."""
        path = tlg_run.menu_music_file(self.settings)
        bench = getattr(self, 'bench_window', None)
        wanted = (bool(self.settings.get('menu_music', True)) and not self.process and path is not None
                  and not (bench and bench.running)   # nor during a benchmark run
                  and not getattr(self, 'track', None))   # quiet while a soundtrack piece plays
        music = getattr(self, 'music', None)
        if music and (not wanted or music.poll() is not None or getattr(self, 'music_path', None) != path):
            self.stop_music()
            music = None
        if wanted and not music and getattr(self, 'music_failed', None) != path:
            tool = tlg_run.music_tool()
            try:
                self.music = subprocess.Popen([str(tool), str(path), '60'], stdin=subprocess.PIPE,
                                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                              env=tlg_run.pad_tool_env(), text=True,
                                              creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0)) if tool else None
                self.music_path = path
            except OSError:
                self.music = None
            if not self.music:
                self.music_failed = path   # silent; tried again when the game folder changes

    def stop_music(self):
        music, self.music = getattr(self, 'music', None), None
        if not music:
            return
        try:
            music.stdin.write('quit\n')
            music.stdin.flush()
            music.wait(1)
        except (OSError, ValueError, subprocess.TimeoutExpired):
            music.kill()

    def close(self):
        if getattr(self, 'bench_window', None):
            self.bench_window.shutdown()
        self.stop_music()
        self.stop_track()
        if getattr(self, 'controller', None):
            self.controller.stop()
        if self.process:
            self.process.terminate()
            if getattr(self, 'practice', False):   # the game thread stops with the window
                try:
                    self.process.wait(timeout=10)
                    self.practice = False
                    practice_save.end(tlg_run.user_dir())
                except Exception:   # the next launcher start puts the saves back
                    pass
        self.root.destroy()


def main():
    # Packaged executable roles: --script <file> runs a preparation script, --play starts the
    # game with the saved settings and no launcher window (shortcuts, Steam).
    args = sys.argv[1:]
    if args[:1] == ['--script'] and len(args) > 1:
        sys.exit(tlg_run.run_script(args[1:]))
    if args[:1] == ['--clear-shader-cache']:
        sys.exit(tlg_run.main(args))
    # RecompLauncher's page can ask for this window instead (tlg_run.recomp_window).
    if args[:1] == ['--play'] and not tlg_run.recomp_window():
        sys.exit(tlg_run.main(args[1:]))
    # The legacy menu was removed (user, 2026-11-07); an old legacy_menu setting is ignored.
    root = tk.Tk(className='tlg-pc')  # matches StartupWMClass in the desktop entry
    apply_theme(root)
    Launcher(root)
    root.mainloop()


if __name__ == '__main__':
    main()
