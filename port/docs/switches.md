# TLG_* switches

Every `TLG_*` environment variable the game, the launcher and the build scripts read, one row each.
Players set most of them through the launcher; the rest are for tests, debugging and builds.

**Kind:** `player` = a launcher or menu choice ends up here; `test` = benchmarks, A/B tests and
scripted runs; `debug` = logs, dumps and hunting one bug; `build` = build and packaging scripts.

**Values:** what the code accepts, with the default in brackets. Where a switch only checks that the
variable exists, any value (even `0`) turns it on; the row says so.

**Adding a switch?** Add its row here, in its section, sorted by name. `tests/test_switches_doc.py`
fails when a switch the code reads has no row, or when a row's switch is no longer used.

## Loader and runtime

The game loader: files, audio, input, system calls, game fixes and crash reports.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_ALLOW_OTHER_EBOOT` | `1` = on (default off) | debug | Starts the game even when eboot.bin is not the game code of update 01.03 (frame rate patches and most fixes then do nothing). Without it the game stops at start with a "The game cannot start" message. |
| `TLG_ASYNC_GUARD` | 0 (or any non-number) = off, 1 = fix, 2 = skip every record (test only) (default 1) | debug | Skips async-compute result records whose pool is already freed, fixing the null-pointer crashes of #86 and related issues. |
| `TLG_ASYNC_GUARD_DETAIL` | 0 = off (default on) | debug | When the async guard skips a record, also logs which pool and what compute work was still open; 0 logs only the "skipped" line. |
| `TLG_AUDIO` | `none` = no sound device (default: SDL audio) | test | `none` runs without an audio device; sound goes to a silent timer, for headless runs. |
| `TLG_AUDIO_DUMP` | file path prefix (default unset = off) | debug | Writes the raw converted sound of each audio port to `<prefix>.port<N>.<ch>ch.<f32\|s16>`. |
| `TLG_AUDIO_LIMITER` | `0` = off (default on) | debug | Stereo fold-down: `0` goes back to the plain clip instead of the limiter that turns loud peaks down. |
| `TLG_AUDIO_STATS` | set to any value = on, even `0` (default off) | debug | Logs audio port timing and how long each audio decode batch takes (a slow batch stalls the game). |
| `TLG_AUDIO_TRACE` | value starting with `1` = on (default off) | debug | Logs sound file opens, failed sound reads, decoder setups and failed decode jobs (first 400), to find missing game sounds. |
| `TLG_BIND_GUARD` | 0 = off, 1 = fix, other numbers = log only (default 1) | debug | Load-crash guard: asks the render thread to refresh a job's bindings again so it never binds freed memory; launcher Debug > Flags can turn it off. |
| `TLG_CLOBBER_RED_ZONE` | bytes; 1 = 128, 2..65536 as given, else off (default off; Linux only) | test | After each handled fault, zeroes that many bytes below the game's stack pointer, to reproduce the Windows red-zone corruption on Linux. |
| `TLG_CPU_CHECK` | `0` = skip (default on) | debug | `0` skips the start-up check that the CPU has the instruction sets the game code needs. |
| `TLG_DMEM_MB` | MiB, 5056..16384; outside that or unset = 5056 | player | Direct memory size reported to the game; set by the launcher when the larger graphics heap is applied. |
| `TLG_FILE_DIRECT` | value starting with `1` = on (default off) | test | Game file reads go straight into the game's buffer, falling back to the bounce buffer on a fault or short read. |
| `TLG_FREEZE_REPORT_SECONDS` | seconds, 0 = off (default 10; only with the GPU on) | debug | After that many seconds without a new frame, writes every thread's wait, position and call stack to the log. |
| `TLG_GAME_NOTES` | value starting with `0` = off (default on) | debug | Turns known-harmless game console errors (unshipped shader cache variants) into one info note per name; 0 writes the game's text unchanged. |
| `TLG_GPU_ID` | graphics card index; unset or negative = automatic (default -1) | player | Which graphics card the game uses (index in Vulkan's list); set by the launcher when a card is chosen. |
| `TLG_DISPLAY` | monitor name as SDL gives it; unset = the main display (unset) | player | The monitor the game opens on (launcher: Video > Monitor; `tlg-pad-tool --displays` lists the names). A monitor that is not connected falls back to the main display with a log line. |
| `TLG_DISPLAY_INDEX` | index in SDL's display list; unset or negative = none (unset) | player | With `TLG_DISPLAY`: picks between two monitors of the same name; used only while the display at that index still has that name. |
| `TLG_HEIGHT_PULL` | 0 (or any non-number) = off (default on) | debug | #122 fix: scales the boy's and Trico's height pull to the frame time above 30 FPS, so the boy can crouch under the slanted rock. |
| `TLG_IME_TEXT` | text (default unset) | test | Every text-entry dialog completes at once with this text instead of opening on screen. |
| `TLG_IMPACT_POST` | 0 (or any non-number) = off (default on) | debug | Above 30 FPS a soldier hit by Trico gets its launch push at the 30 FPS pace, so it no longer flies too far. |
| `TLG_IMPORT_TRACE` | number n; non-number or <= 0 = 50; empty/unset = off | debug | Logs the first n calls of each system import (name, first four arguments, caller), to see what precedes a crash. |
| `TLG_INPUT_TIMING` | `0` = off (default on) | player | Keeps button and stick hold counts at 30 FPS timing at any frame rate; a toggle on the Qt launcher's Fixes screen. |
| `TLG_ISA_REWRITE` | `0` = never, `1` = every set, or a list (`movbe,bmi1,lzcnt,sse4a`) (default: only the sets the CPU lacks) | test | Which CPU instruction sets get rewritten in the game code; the launcher also reads it to decide whether to build the rewrite table. |
| `TLG_JAPANESE_FALLBACK` | exactly `1` = on (default off) | player | Hides the French root text archives so the EU game shows Japanese text; set by the launcher when Japanese is chosen. |
| `TLG_KEY_MAP` | comma list `<ps4 button>=<key or mouse name>`, `\|` for several, `none` (default: tlg.ini key_map) | player | Keyboard and mouse button remap; overrides tlg.ini's key_map and is shown on the in-game controls page. |
| `TLG_LANGUAGE` | PS4 language number (default 1 = English US) | player | System language the game sees; set by the launcher from the chosen language. |
| `TLG_MEMSET_DISCARD` | value starting with `0` = off (default on) | debug | Memory pages the game fully overwrites (4 KB or more) skip reading back what the GPU left there. |
| `TLG_MENU_CONFIRM` | `circle` = Circle confirms; anything else = Cross (default) | player | Which button confirms in system dialogs; set by the launcher from its menu_confirm setting. |
| `TLG_MINIDUMP` | `0` = off (default on; Windows only) | debug | On a crash, writes a small dump file to user/crashes (newest 5 kept) and names it in the log. |
| `TLG_MODS_DIR` | folder path (default: user folder/mods) | player | Mods folder the launcher scans for cheat/patch XML files; the game reads it only for TLG_MOD_TRACE. |
| `TLG_MOD_TRACE` | value starting with `1` = on, needs TLG_MODS_DIR set (default off) | debug | Logs the first 32 game file opens that land inside the mods folder. |
| `TLG_MOTION` | `off` = real sensors off (default on) | player | `off` ignores the controller's real gyro and accelerometer; the simulated tilt still works. |
| `TLG_MOTION_BUTTON` | SDL gamepad button name (default `misc1`) | player | Button that toggles sensor mode (simulated tilt/shake from the stick); only used with TLG_SENSOR_MODE=1. |
| `TLG_MOUSE_LOG` | value starting with `1` = on (default off) | debug | Logs the stick and button input the game gets from the mouse. |
| `TLG_MOUSE_TEST` | value starting with `1` = on (default off) | test | Plays an 8 s loop of synthetic mouse motion, clicks and wheel notches through the real input path, and logs it. |
| `TLG_NGS2_TRACE` | file path (default unset = off) | debug | Records how the game drives the native NGS2 sound library (creates, voice parameters, buffer layouts) into a summary file. |
| `TLG_NGS2_TRACE_WAV` | file path, needs TLG_NGS2_TRACE (default off) | debug | Also writes the first render buffer (the mastered mix) as a float WAV file. |
| `TLG_PAD_FILE` | file path (default unset = off) | test | Scripted input: button names, stick values and motion tokens in this file are held while listed; re-read when it changes. |
| `TLG_PAD_GUID` | SDL controller GUID, or `auto`/empty (default `auto`) | player | Only this controller is read, others ignored; set by the launcher's Controller page. |
| `TLG_PAD_MAP` | comma list `<ps4 button>=<SDL gamepad button>`, `\|` for several, `none` (default: built-in layout) | player | Gamepad button remap; set by the launcher from its pad_map setting. |
| `TLG_PAD_RECORD` | file path (default unset = off) | test | F9 starts and stops recording the pad state with timestamps into this file. |
| `TLG_PAD_REPLAY` | file path (default unset) | test | Plays back a TLG_PAD_RECORD recording once the token `replay` appears in TLG_PAD_FILE. |
| `TLG_RED_ZONE_REWRITE` | `0` = off, `1` = on (default on Windows, off on Linux) | test | Protects data the game keeps just below its stack pointer from Windows' fault handling (#29, #41); the launcher reads it to build the table. |
| `TLG_REINIT_LOCK` | 0 (or any non-number) = off (default on) | debug | #19 load-crash fix: one lock around a buffer re-init and the render thread's rebuild of it; launcher Debug > Flags can turn it off. |
| `TLG_RESTART_COMMAND` | command line (default unset = no restart) | player | Command the game runs to restart itself (settings needing a restart, end credits); set by the launcher, empty in benchmarks so the game exits instead. |
| `TLG_SAVE_TOAST` | `0` = off (default on) | player | Shows "Game saved" in the corner after each save. |
| `TLG_SEMA_FAST` | value starting with `0` = off (default on) | debug | #41 fast semaphores: each has its own lock and an ID table; launcher Debug > Flags can turn it off. |
| `TLG_SENSOR_MODE` | value starting with `1` = on (default off) | player | Allows sensor mode, where L3+R3 or TLG_MOTION_BUTTON toggles stick-driven tilt and shake for motion prompts. |
| `TLG_STICK_DEADZONE` | fraction 0..0.5 (default 0.10) | player | Stick dead zone against drift; rest of the range is rescaled; set by the launcher from its stick_deadzone percent. |
| `TLG_STICK_DEADZONE_RIGHT` | fraction 0..0.5 (default: same as TLG_STICK_DEADZONE) | player | Separate dead zone for the right stick; set by the launcher. |
| `TLG_WALK_STICK` | fraction 0.1..1 (default 0.5) | test | How far the move keys push the left stick while the walk key (default Left Ctrl) is held (issue #154). |
| `TLG_STOP_REPORT_MS` | milliseconds, 0/unset = off | debug | Logs every thread's state when no frame comes for that long, and again at 2, 4 and 8 times it; launcher Advanced logging sets 250. |
| `TLG_STRICT_HANDLES` | set to any value = on, even `0` (default off; Windows only) | debug | Makes Windows report any use of a closed or invalid handle as a crash. |
| `TLG_TEST_CRASH` | seconds (default unset; Windows only) | test | Crashes the game on purpose after that many seconds, to test the crash report and dump file. |
| `TLG_POWER_THROTTLING` | `1` = keep Windows' default (default: power throttling off for the game) | test | Windows only. By default the game opts out of Windows power saving (EcoQoS: low clocks, efficiency cores), issue #169. `1` lets Windows throttle it again, for an A/B run. |
| `TLG_PROCESS_PRIORITY` | `normal` / `0`, `above` (default), `high` | test | Windows only. The game's process priority class for the CPU and the GPU (D3DKMT scheduling class), issue #169; from bloodborne_pc (@deadinside28). `normal` = Windows' default. |
| `TLG_GPU_THREAD_PRIORITY` | `0` (default) off, `1` above normal, `2` highest | test | Windows only. Raises the GPU command processor, Vulkan recorder and present threads above the game's threads, issue #169. Off by default: in bloodborne_pc it let the game send half-written command buffers at loads. |
| `TLG_THREAD_PRIO` | value starting with `1` = on (default off) | test | Lowers the host priority of game threads whose PS4 priority is below normal; never raises it. |
| `TLG_TOGGLE_FILE` | file path holding one or two numbers (bit masks) (default unset) | debug | Optimizations whose bits are set in the file are switched off while the game runs; re-read every 250 ms. |
| `TLG_TRACE_SEMA` | set to any value = on (default off) | debug | Logs every blocking semaphore wait, for deadlock hunting (capped at 2000 lines with TLG_VERBOSE_LOG). |
| `TLG_TRICO_GUARD` | 0 (or any non-number) = off (default on) | debug | #37 boot-crash fix: the per-frame scene copy skips Trico for one frame while his model part is not ready yet. |
| `TLG_TRIGGER_THRESHOLD` | fraction 0.02..0.9 (default about 0.12) | player | How far L2/R2 go down before they count as pressed; set by the launcher from its trigger_threshold percent. |
| `TLG_TROPHY_TEST` | `next` or a trophy number (1 = first); other text = next (default unset) | test | Unlocks one trophy 20 s after start into a separate trophies_test.txt; launcher Debug > Flags can set `next`. |
| `TLG_TSC` | `process` = process clock (default: host rdtsc) | debug | `process` gives the game a 1 GHz process clock instead of the CPU timestamp counter, for hosts whose counter differs per core. |
| `TLG_USER_NAME` | text (default `Hunter`) | player | Player name the game sees, also the starting text of an empty text-entry dialog. |
| `TLG_VERBOSE_LOG` | number; nonzero = on (default 0) | debug | Detailed runtime logging (file opens, semaphore timeouts and more). |
| `TLG_WAIT_STATS` | value starting with `1` = on (default off) | debug | Counts what each thread spends blocked in marked waits and logs a summary every 5 s. |

## Settings, menu, Lua and overlay

Most of these override a tlg.ini key for one launch; the in-game menu and the launcher set the same keys.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_APP_ID` | any text (`tlg-pc`; empty = default) | player | App id the desktop uses to match the window to the launcher entry (Alt+Tab, dock). Launcher sets it per game. |
| `TLG_APP_NAME` | any text (`The Last Guardian`; empty = default) | player | Name the desktop shows for the game window; also used by the overlay. Launcher sets it per game. |
| `TLG_ARENA_RELEASE` | 0/1 (1) | debug | Overrides tlg.ini `arena_release`: give buffer memory back when the game unmaps it (menu "Debug: give back freed buffer memory"). |
| `TLG_ASYNC_SHADERS` | number, non-zero = on (off) | test | Builds shaders in the background instead of waiting; draws are skipped meanwhile (can cause overexposed frames). Env only, not stored; tests only. |
| `TLG_BUTTON_ICONS` | `playstation`/1, `xbox`/2, `keyboard`/3, else 0 (0 = follow the device used last) | player | Overrides tlg.ini `button_icons`: which button icons the game shows. |
| `TLG_CACHE_FLUSH_ON_EXIT` | `0` = off, anything else = on (on) | debug | At exit, waits at most 2 s for queued shader-cache writes to finish. |
| `TLG_CAS` | 0/1 (1) | debug | Overrides tlg.ini `cas`, but that key is no longer used (one Sharpening setting since 2026-11-07): no effect. |
| `TLG_COLOR_ADJUST` | 0/1 (1) | player | Overrides tlg.ini `color_adjust`: apply brightness/contrast/saturation/gamma to the final SDR picture (not HDR). |
| `TLG_CONFIG` | file path (`tlg.ini` in the working folder) | player | Which settings file to load and save. Launcher sets it to the user folder's tlg.ini. |
| `TLG_COPY_GPU_BUFFERS` | `1`/`y`/`t` = on, else off (off) | debug | Emulator setting: copy GPU buffers instead of using game memory directly (shadPS4 option). |
| `TLG_COPY_THREADS` | number 0..16 (a quarter of available CPU threads, clamped 1..4) | debug | Number of helper threads for large game-memory copies; 0 = no helper threads. |
| `TLG_CREDITS_FPS` | `30` \| `60` \| `unlocked` (tlg.ini `credits_fps`, default 30) | test | Frame rate of the end credits; wins over the tlg.ini value. Used by benchmarks. |
| `TLG_DEFERRED_READBACK` | `0` = off, anything else = on (on) | debug | Overrides tlg.ini `deferred_readback`; texture cache also reads it directly: only the thread that needs GPU results waits for them. Launcher Advanced readback dialog. |
| `TLG_DIRECT_MEMORY_ACCESS` | `1`/`y`/`t` = on, else off (off) | debug | Shaders read constants straight from game memory; uses a separate shader cache folder ("-dma"); slower. Launcher Advanced. |
| `TLG_DLAA` | 0/1 (1) | debug | Overrides tlg.ini `dlaa` (anti-aliasing on). Normally derived from the upscaler choice, so setting it can disagree with TLG_UPSCALER. |
| `TLG_DLSS_PRESET` | number 0..15 (0 = driver default; 1..15 = presets A..O) | player | Overrides tlg.ini `dlss_preset`: which DLSS model preset to use. |
| `TLG_DUMP_SHADERS` | `1`/`y`/`t` = on, else off (off) | debug | Emulator setting: write game shaders to disk. |
| `TLG_ENGINE_FPS` | `30`, `60`, `120`, `240`, `1000`; other = 120 (tlg.ini `engine_fps`, default 120) | player | Game engine update rate for this launch; also the present limit. Launcher always sets it (30/60/120/1000). |
| `TLG_FG` | 0 off, 1 DLSS FG, 2 FSR 3.1 FG; other = 0 (0) | player | Overrides tlg.ini `frame_generation`: frame generation type; blocked at 30 FPS or below. |
| `TLG_FPS_LIMIT` | number; -1 = none, 0 = no limit, >0 = cap (-1) | test | Fixed present frame cap; when set at all, the menu FPS limit no longer changes it live. |
| `TLG_FRAMES_AHEAD` | 1, 2 or 0 (= unbounded); other = 1 (1) | player | Overrides tlg.ini `frames_queued`: how many frames the GPU thread may run ahead of the GPU (menu "Frames queued"). |
| `TLG_FRAME_CAPTURE_KEY` | `1` = on, else off (off) | debug | Gives F11 to frame capture instead of the windowed/fullscreen toggle. |
| `TLG_FRAME_STATS` | driver: `1`/`y`/`t` = on; GPU thread/draw prep: any value (even 0) = on (off) | test | Prints flip rate and frame time spread every 5 s plus GPU-thread stats. Launcher default env sets 1. |
| `TLG_FSR1` | 0/1 (forced off) | debug | Overrides tlg.ini `fsr1`, but FSR 1 was removed (2026-11-10) and the value is always forced off: no effect. |
| `TLG_FSR_SHARPNESS` | number 0..4 (1.75 = 175%) | player | Overrides tlg.ini `sharpness`: sharpening strength (AA step's RCAS, or CAS on the final picture capped at 100%). |
| `TLG_FSR_VELOCITY` | number 0..1 (1.0) | player | Overrides tlg.ini `fsr_velocity`: how much motion cuts the FSR 3 history. |
| `TLG_FULLSCREEN` | `1` = on, else off (off) | player | Older launchers: asks for borderless fullscreen when the saved display mode is windowed. |
| `TLG_GC_LIVE_BUDGET` | 0/1 (1) | debug | Overrides tlg.ini `gc_live_budget`: texture cleanup follows the driver's live VRAM budget; 0 = start-up limits only. |
| `TLG_GPU_LOG` | `trace` \| `debug` \| `info` \| `warning` \| `error` (`warning`) | debug | Log level of the GPU side. Launcher Advanced logging sets `info`. |
| `TLG_GPU_USER_DIR` | folder path (set from probe `--user` if unset) | player | GPU user folder: shader cache, screenshots, captures, DLSS files. |
| `TLG_GRIP_AUTO` | `1` = on (off) | test | Grip test: each time the boy is off Trico for 3 s he is put back above Trico to test his grip. |
| `TLG_GRIP_CYCLE` | seconds (unset: no loop) | test | Grip test (with TLG_GRIP_AUTO): after the boy has held on to Trico this many seconds, drop him again, so the grip repeats in a loop. Pasted into the grip Lua as `_TLG_GCYCLE`. |
| `TLG_GRIP_JUMP` | number, pasted raw into Lua as `_TLG_GJUMP` (unset = nil) | test | Grip test: place the boy this far from Trico and let him jump on; result logged after 15 s; with TLG_PAD_FILE the port presses run+jump. |
| `TLG_GRIP_LOG` | `1` = on (off) | test | Per-tick log of the boy's physics state (AMD fall-off test). |
| `TLG_GRIP_PASSIVE` | any value = on (off) | test | Grip test only watches and logs; the boy is not moved. |
| `TLG_GRIP_REPLAY` | any value = on (off) | test | Grip test logs the boy's state for a recorded pad replay (with TLG_PAD_REPLAY/TLG_PAD_FILE). |
| `TLG_GRIP_SPOT` | `x,y,z`, pasted raw into Lua (unset = computed spot) | test | Grip jump test: exact spot to place the boy instead of the computed one. |
| `TLG_HDR` | 0/1 (1) | player | Overrides tlg.ini `hdr`: use the game's HDR10 output when Windows HDR is on; read at start only. |
| `TLG_HIDE_HINTS` | 0/1 (0) | player | Overrides tlg.ini `hide_hints`: hint boxes are never shown; tutorial logic still runs. |
| `TLG_INTERNAL_HEIGHT` | number (1080) | debug | Emulator setting: internal screen height. |
| `TLG_INTERNAL_WIDTH` | number (1920) | debug | Emulator setting: internal screen width. |
| `TLG_JITTER` | 0/1 (1) | debug | Overrides tlg.ini `jitter`: sub-pixel camera jitter for DLAA/FSR/TAA. Launcher default env sets 1. |
| `TLG_JITTER_DEBUG` | `1` = on (off) | debug | F7 switches jitter (not saved); F6 logs the draw map and jitter suspects of one frame plus a frame capture. |
| `TLG_LAB` | file path (unset = off) | debug | File of Lab tab tuning rows, re-read while running; started by tools/jitter/start.cmd. |
| `TLG_LANG_FONT` | font file path (unset = built-in) | player | Font file used for a language pack (face 0). |
| `TLG_LANG_PACK` | path of a language JSON (unset = English) | player | Language pack to load. Launcher sets it. |
| `TLG_LEAF_AO` | `off` or `strength 0..1[,radius m 0.1..10[,material 0..31...]]` (tlg.ini `leaf_ao`; material 14) | test | Overrides tree-crown shade darkening; `off` leaves the shader pass out. Parsed once. |
| `TLG_LEVEL_SELECT` | 0/1 (0) | player | Overrides tlg.ini `level_select`: unlock the game's level select and QA menu. |
| `TLG_LUA_DUMP` | folder path (unset = off) | debug | Writes every Lua chunk the game loads into this folder. |
| `TLG_LUA_EXEC` | file path (unset = off) | test | Runs the Lua file once each time it changes (live console). Used by scene check. |
| `TLG_MEMORY_LINE_S` | seconds (unset = off) | debug | Prints buffer arena pieces every N seconds (issue #79). |
| `TLG_MOD_FOXTAIL` | 0/1 (0) | player | Overrides tlg.ini mod key: brings back the cut foxtail toy (Trico Tricks buttons). |
| `TLG_MOD_HINTS` | 0/1 (0) | player | Overrides tlg.ini mod key: plays 23 cut narrator hints. |
| `TLG_MOD_HORNS` | 0/1 (0) | player | Overrides tlg.ini mod key: the boy wears ICO horns. |
| `TLG_MOD_MISCHIEF` | 0/1 (0) | player | Overrides tlg.ini mod key: makes the cut trophy "Mischief" winnable. |
| `TLG_MOD_PLAYS` | 0/1 (1) | player | Overrides tlg.ini mod key: sealed act where Trico sniffs and paws the boy. |
| `TLG_MOD_THROW_UP` | 1 = on, else 0 (0) | player | Overrides tlg.ini mod key: Trico throws up after eating many barrels. |
| `TLG_MOD_TREASURES` | 0/1 (0) | player | Overrides tlg.ini mod key: own every treasure (written to the save). |
| `TLG_MOUSE` | 0/1 (1) | player | Overrides tlg.ini `mouse_enabled`: the mouse turns the camera. |
| `TLG_MOUSE_DIRECT` | 0 = off (on) | test | 0: the mouse moves the right stick instead of turning the camera directly (the fallback for a game version without the camera hooks). |
| `TLG_MOUSE_INVERT_Y` | 0/1 (0) | player | Overrides tlg.ini mouse invert Y. |
| `TLG_MOUSE_SENS` | number 0.05..10 (3.0) | player | Overrides tlg.ini `mouse_sensitivity` (menu allows 0.1..5). |
| `TLG_NO_TRICO_CAM` | any value = on (off) | test | Grip test: every 0.5 s switches off Trico's attention camera zones so the camera stays put. |
| `TLG_NULL_GPU` | `1`/`y`/`t` = on, else off (off) | debug | Emulator setting: skip GPU work (null GPU). |
| `TLG_OBJECT_MOTION` | number, non-zero = on (off) | test | Object motion vectors for the upscaler; env only, stored value ignored. Launcher Debug Flags tab; costs ~10% FPS. |
| `TLG_PC_DOOR` | `0` = off (default on) | debug | The "PC Settings" row in the game's own Options list (title screen and pause menu) that opens the settings menu; 0 leaves the game's menu code untouched. |
| `TLG_PAUSE_QUIT` | `0` = off (default on) | debug | The "Exit game" row under Back in the game's pause menu (issue #164; the disc's own picture and question): Yes saves the settings and closes the game; 0 leaves the pause menu untouched. |
| `TLG_PERF_DIAG` | `1` = on (off) | debug | Reports where GPU waits and drains go. Launcher Advanced logging. |
| `TLG_PHYS_CORES` | `1` = on (off) | test | Sizes helper threads and spin budgets by physical cores instead of SMT threads. |
| `TLG_PIPELINE_CACHE` | `1`/`y`/`t` = on, other value = off (on) | debug | Emulator setting: Vulkan pipeline cache. |
| `TLG_PRESENT_MODE` | text (`Mailbox`) | debug | Emulator setting: Vulkan present mode. Read on every call, not cached. |
| `TLG_RCAS` | 0/1 (1) | debug | Overrides tlg.ini `rcas`, but that key is no longer used (one Sharpening setting): no effect. |
| `TLG_REACTIVE` | 0/1 (0) | player | Overrides tlg.ini `reactive`: FSR 3 reactive mask (not with FSR 4). |
| `TLG_REACTIVE_MAX` | number 0..1 (0.9) | player | Overrides tlg.ini `reactive_max`: upper limit of the FSR 3 reactive mask. |
| `TLG_REACTIVE_SCALE` | number 0..16 (1.0) | player | Overrides tlg.ini `reactive_scale`: strength of the FSR 3 reactive mask. |
| `TLG_REACTIVE_THRESHOLD` | number 0..1 (0.2) | player | Overrides tlg.ini `reactive_threshold`: threshold of the FSR 3 reactive mask. |
| `TLG_READBACKS` | 0 Disabled, 1 Relaxed, 2 Precise (1) | debug | Emulator setting: how GPU results are read back by the CPU. Launcher sets 2. |
| `TLG_READBACK_LINEAR` | `1`/`y`/`t` = on, else off (off in code) | debug | Emulator setting: linear readbacks; launcher default env sets 1 (auto exposure needs it, #38/#40). |
| `TLG_READBACK_REUSE_DIAG` | exactly `1` = on (off) | debug | Counts how often read-back memory is reused, and fault sites (diagnostics). |
| `TLG_RENDER_RES` | `WxH`, non-empty = on (off) | debug | Older start-up-patched game resolution path; no FSR 4/TAA native. Compatibility only. |
| `TLG_RENDER_RESOLUTION` | `WxH` (= output size) | player | Render size below the output; the engine upscales it with DLSS/FSR/game pass. Launcher sets it from the Quality choice. |
| `TLG_RESOLUTION_PATCH` | `WxH`; bad value = 1920x1080 (unset = off) | player | Output/game frame size; forces Native AA preset. Launcher sets it when the resolution patch is applied. |
| `TLG_SETTINGS_RELOAD` | file path (unset = off) | test | When this file appears (checked each frame) it is deleted and tlg.ini is read again. |
| `TLG_SHADER_PREBUILD` | 0/1 (1) | player | Overrides tlg.ini `shader_prebuild`: build the shipped shader list into the cache in the background at start. |
| `TLG_SHADOW_DISTANCE` | number 0..400 (100) | player | Overrides tlg.ini `shadow_distance`: % of the game's shadow distance (menu 10..100). |
| `TLG_SHADOW_LITE` | number 0..400, meant 0/1 (0) | player | Overrides tlg.ini `shadow_lite`: 1 leaves out the closest of four sun shadow layers. |
| `TLG_SHOW_FPS` | 0/1 (0) | player | Overrides tlg.ini `show_fps`: performance overlay (F10 toggles). |
| `TLG_SLOT_LOCK` | `0` = off, else on (on) | debug | 0 = old way: no lock around the slot free list. |
| `TLG_SLOT_STABLE` | `0` = off, else on (on) | debug | 0 = old way: slot blocks move when the list grows. |
| `TLG_SLOW_MOTION` | 0 = cap at 30 FPS, 1 = skip (tlg.ini `slow_motion`, default 0) | test | How slow-motion scenes are handled; wins over the tlg.ini value. |
| `TLG_SMAA` | 0/1 (0) | player | Overrides tlg.ini `smaa`: SMAA 1x on the final picture, HUD included. |
| `TLG_STALE_READBACK` | exactly `1` = on (off; tlg.ini default 1) | debug | Overrides tlg.ini `stale_readback`; texture cache reads it directly: CPU sees last frame's GPU copy instead of waiting (needs deferred readback). Risky. |
| `TLG_START_POINT` | `<stage>:<area>` (unset = normal start) | test | Warps to this point a second after the title screen. Launcher "Start at..." and benchmark set it. |
| `TLG_TEXPACK_DIR` | folder path (`texpack`) | player | Root folder of the texture pack. Launcher sets it. |
| `TLG_TRICOPILOT` | `1` = on (off) | test | Self-driving Trico for the whole run (benchmark). |
| `TLG_TRICOPILOT_CAM` | `near` \| `middle` \| `far` \| `game` (middle) | test | Camera that watches Trico while Tricopilot drives (benchmark tab). Picture only, not the numbers. |
| `TLG_TRICO_DROOL` | 0 off, 1 always, 2 as planned; other = 0 (0) | player | Overrides tlg.ini `trico_drool`: Trico drools (2 = when he wants the smell pot/bottle). |
| `TLG_TRICO_HELMET` | 0..4; other = 0 (0) | player | Overrides tlg.ini `trico_helmet`: 0 story, 1 armour helmet, 2 broken, 3 other Trico's mask, 4 none. |
| `TLG_BOY_LOOK` | 0..11; other = 0 (0) | player | Overrides tlg.ini `boy_look`: 0 the boy, 1..10 village children A..J, 11 the tattoo boy (the game's own cutscene models). |
| `TLG_BOY_TATTOOS` | 0..4; other = 0 (0) | player | Overrides tlg.ini `boy_tattoos`: 0 as in the story, 1 none, 2 full, 3 full and glowing, 4 faded. The game's own tattoo level and glow on the boy's skin material only; the save keeps its own level. |
| `TLG_TRUST_METER` | 0..2 (0) | player | Overrides tlg.ini trust meter: Trico's trust level 1-16 bottom left (1 always, 2 only in pause menu). |
| `TLG_UPSCALER` | `off` \| `fsr3` \| `fsr4` \| `fsr411` \| `taa` \| `dlss` \| `xess`; other = off (tlg.ini `upscaler`) | player | Which AA/upscaler to use; `fsr411` (experimental) is not in the menu or launcher: env or tlg.ini only. Temporal upscaler/camera motion treat `none` as "no upscaler". |
| `TLG_UPSCALE_PRESET` | 0..6; 5/6 load as 0 (tlg.ini `preset`) | player | Overrides tlg.ini `preset`: 0 Native AA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance. Launcher also reads it for render size. |
| `TLG_VBLANK_HZ` | number; <=0 = 480 Hz and display-refresh limit (60) | debug | Emulator setting: simulated vblank rate. Launcher sets 240 (1000 when unlocked). |
| `TLG_VK_MARKERS` | `1`/`y`/`t` = on, else off (off) | debug | Adds game and host debug markers to Vulkan commands. |
| `TLG_VK_VALIDATION` | `1`/`y`/`t` = on, else off (off) | debug | Vulkan validation layer (needs Vulkan SDK). Launcher Debug Flags tab. |
| `TLG_VK_VALIDATION_SYNC` | `1`/`y`/`t` = on, else off (off) | debug | Vulkan validation of synchronization. |
| `TLG_WINDOW_ICON` | BMP file path (unset = no icon) | player | Window icon; launcher converts the game's icon0.png to BMP and sets it. |
| `TLG_WRITE_ATTRIB` | `1` = on (off) | test | Reports shaders whose writable buffers mark most game memory; readback change measurement. Scene check only. |
| `TLG_WRITE_LOG` | 1 = log at write, 2 = log at decode on GPU thread (off) | debug | Ring of GPU writes to game memory, printed near a fault. Launcher Advanced logging sets 2. |

## GPU memory: buffers, textures, readbacks

Buffer cache, texture cache, page manager and GPU memory budget.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_ASYNC_FENCES` | `1` = on (default off; also needs the AsyncFences toggle) | player | Signals guest fences once queued guest-memory copies finish instead of waiting for them; measured slower (79 vs 83 FPS). Launcher Advanced readback dialog. |
| `TLG_BLOCK1D` | `1` = on (default off) | player | Creates block-compressed 1D textures as 2D images of height 1, for drivers that refuse BC 1D images. Launcher Advanced dialog. |
| `TLG_BUFFER_READBACK_BATCH_MB` | MiB, clamped 1-256; 0/invalid = batching off (default: graphics setting readback_batch, off) | test | Lets GPU-dirty buffer islands share one readback completion; when set, overrides the readback_batch setting. |
| `TLG_BUFFER_READBACK_STATS` | `1` = on, anything else off (default off; forced on by TLG_WRITE_ATTRIB=1) | debug | Prints readback batching statistics; the launcher sets it to 1 by default at 60/120/unlocked FPS. |
| `TLG_BUFFER_READBACK_WINDOW_KB` | KiB, power of two 64-4096; invalid = default (512) | test | Window size for deferred buffer readbacks; logs the size when set. |
| `TLG_BUFFER_STATS` | `1` = on (default off) | debug | Every 5 s prints buffer bindings per guest region, reuse distance and GPU frame lag (read in buffer cache and rasterizer). |
| `TLG_DCB_STATS` | starts with 1/y/t = on (default off) | debug | Every 5 s prints graphics command buffer structure: draws per buffer and state set before the first draw. |
| `TLG_FAULT_LOOP_HEAL` | `0` = report only (default on) | debug | When one page keeps faulting, re-applies protection (~100k faults) then opens the page (~400k) so the game unfreezes. |
| `TLG_FAULT_NODRAIN` | `1` = on (default off since v0.7.3) | debug | Read-fault downloads skip the draw-pipe drain when safe; parked after device lost in s04 _110_WatersideGarden.._160_FAEnd. Launcher Debug > Flags. |
| `TLG_FAULT_PROFILE` | `1` = on (default off; Linux/Win64) | debug | Every 5 s prints the guest instructions whose faults on GPU-tracked pages cost the most time. |
| `TLG_FAULT_WINDOW` | KiB, clamped 4-1024, rounded up to power of two (default 256; 4 = off; also needs FaultWindow toggle) | test | A write fault unprotects this aligned window around the faulting page, not just the page. |
| `TLG_GC_BATCH_DOWNLOAD` | `1` = on (default off) | player | Texture collector waits for the GPU once for all evicted GPU-written images instead of once per image. Launcher Advanced dialog. |
| `TLG_GC_BUDGET_MB` | MB; unset/0 = no forced budget (launcher sets 7000 via vram_budget_mb; outside env wins) | player | Fixed texture-cache budget; collection starts at 70/85/95% of it; on iGPUs the lower driver budget is used. |
| `TLG_GC_CRITICAL_AGE_MS` | ms (default 1000; 0 = old rule) | test | Above the critical mark, images used within this time are not evicted. |
| `TLG_GC_FIX` | bitmask (default 3; 0 = old collector) | test | Bit 1: LRU walk stops early; bit 2: unfreeable images move to the back, max 256 visited per pass; logs when not 3. |
| `TLG_GC_MIN_AGE_MS` | ms (default 5000; 0 = old rule) | test | Images used within this time are never evicted by the texture collector. |
| `TLG_GC_PAGE_DIAG` | any value = on, even `0` (default off) | debug | The texture memory report also lists which pages hold the most images. |
| `TLG_GC_PRESSURE_PERCENT` | N, clamped 10-75 (default off) | test | Under an 8 GiB budget raises the pressure mark to N% of VRAM, capped at the critical mark (SpartanPort rule). |
| `TLG_GC_SMALL_AGE_MS` | ms (default 2000; 0 = sweep off) | test | Every 250 ms frees tiny images unused this long, except GPU-written ones. |
| `TLG_GC_SMALL_BYTES` | bytes (default 4096) | test | Size limit for what counts as a tiny image in the small-image sweep. |
| `TLG_HOT_PAGES` | `1` = on (default off; also needs HotPages toggle) | test | Pages written over and over stay writable and are uploaded on every use; measured slower (33 FPS). |
| `TLG_IMAGE_FLAGS_FIX` | `0` = off (default on) | debug | Updates image flags atomically, avoiding lost CpuDirty and Picked freezes; 0 restores plain updates. |
| `TLG_LEGACY_DISCARD_RANGES` | `1` = old way (default off) | debug | Buffer cache: a memcpy/memset over whole pages also drops their GPU-written ranges, so a later download can't copy stale GPU bytes over newer game data (AntennaRoom black wedges); 1 keeps the ranges as before. Read at start. |
| `TLG_LRU_LOCK` | `0` = old unlocked way (default on) | debug | Locks the texture LRU cache for Touch/Free/Insert across GPU threads. |
| `TLG_MAX_BUFFER_MB` | MB; 0/unset = driver limit | debug | Lowers the buffer-size limit the arenas see, to reproduce AMD Windows (2048) or RADV (4095) limits. |
| `TLG_PAGE_HISTORY` | `1` = on (default off) | debug | Keeps recent page-tracking changes to print in the FAULT LOOP report. Launcher Advanced logging and Debug > Flags. |
| `TLG_RB_ASYNC` | `1` = on (default off; -20% on condor) | test | Prefetches the arena's other dirty islands on the side queue. |
| `TLG_RB_EXACTWRITE` | `0` = off (default on) | test | A write fault downloads only the islands on the written page, not the whole read window. |
| `TLG_RB_FALSESHARE` | `1` = on (default off) | test | Skips write-fault round trips when the pages hold no undownloaded GPU bytes; no gain measured. |
| `TLG_RB_GATHER_PAGE` | `0` = per island (default on) | test | The write-fault neighbour gather decides per page instead of per island. |
| `TLG_RB_HOT` | `0` = off (default on) | player | Hot readbacks (SotC opt11, @Oussama268): small regions read back again and again stay readable; halves readbacks. Launcher Advanced dialog. |
| `TLG_RB_PREWAIT` | `0` = off (default on) | test | The faulting thread waits for the GPU writer itself instead of stalling the GPU command thread in the callback. |
| `TLG_RB_STALESKIP` | `0` = off (default on) | test | Skips the wait and copy for islands with no GPU write since their last download. |
| `TLG_RB_TICKWAIT` | `0` = full Finish() (default on) | test | Waits only for the last writer's tick before the side-queue copy instead of a full GPU finish. |
| `TLG_RB_WINDOW` | KiB, clamped 64-8192, rounded up to power of two (default 512) | test | Download window size for fault readbacks. |
| `TLG_RB_WRITEGATHER` | KiB, clamped 64-8192, rounded up to power of two (default 512; 0 = off) | test | A write fault also downloads finished neighbouring GPU islands within this window. |
| `TLG_READBACK_QUEUE_ENTRIES` | count; unset/0/invalid = default (64) | test | Maximum pending deferred image readback copies. |
| `TLG_READBACK_QUEUE_MB` | MiB; unset/0/invalid = default (64) | test | Maximum pending bytes for deferred image readbacks. |
| `TLG_READBACK_STATS` | `1` = on (default off) | debug | Every 5 s prints readback stats: downloads, queue/flush/finish ms, deferred/eager counts, guest waits. |
| `TLG_RESIDENCY_GRANULE_MB` | MiB (default 16; 0 = per block) | debug | Makes buffer memory resident in granules of this size (#79, AMD Windows submit OOM). Launcher Debug > Flags unticked sets 0. |
| `TLG_STENCIL_LOCK` | `0` = off (default on) | debug | Holds the texture cache mutex while linking a depth target's stencil image. |
| `TLG_STREAM_MEMORY` | `device` \| `host` \| `cached` (default `cached`; other = cached) | test | Chooses where the per-draw stream buffer lives; device = VRAM through the BAR (slow on NVIDIA laptops). |
| `TLG_TEST_BIND_REFUSE` | n; 0/unset = off | test | Refuses every n-th sparse bind batch as out of device memory, to test the full-card retry path. |
| `TLG_UFFD` | `1` = on (default off; Linux only) | test | Tracks writes with userfaultfd write-protection instead of mprotect; falls back to signals when unsupported. |
| `TLG_WORK_RETIRED` | `0` = off (default on) | debug | sceGnmSubmitDone reports idle only once the draw-recording thread and its deferred fences are done too. |

## Renderer

Vulkan renderer, upscalers, presentation and GPU tools.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_AA_BACKPORT` | bit mask (default `63` = all on); `0` = off | test | AA logic from the new engine: 1 a bad frame is skipped, not the session; 2 log and count silent skips; 4 DLSS / XeSS hand over to FSR 4 / FSR 3.1 and retry after a menu change; 8 no sky draw: run on the learned images; 16 clear the AA history at camera cuts; 32 the game's own camera values. |
| `TLG_AA_BP_BAD_AT` | frame number (default 0 = off) | test | Backport test: from this frame on, `TLG_AA_BP_BAD_COUNT` frames are made bad on purpose, to check that only those frames are skipped. |
| `TLG_AA_BP_BAD_COUNT` | number of frames (default 0) | test | How many bad frames `TLG_AA_BP_BAD_AT` makes. |
| `TLG_AA_BP_FAIL_DLSS` | call number (default 0 = off) | test | Backport test: DLSS fails once at this call, to check the hand-over to FSR. |
| `TLG_AA_BP_RETRY_MS` | milliseconds (default 0 = off) | test | Backport test: after a hand-over, ask for DLSS again after this time (what a menu change does). |
| `TLG_AA_CUT_HOOK` | `0` = off; unset/other = on | test | Hooks the game's camera-cut code so the AA history is cleared at a cut (`TLG_AA_BACKPORT` bit 16) and the game camera is read (bit 32); 0 leaves the game code alone. |
| `TLG_BACKGROUND_WARMUP` | `0` = off; unset/other = on (default on) | player | Loads cached pipelines in the background while the game runs (corner progress note); 0 blocks on a loading screen until all are built. Launcher Advanced toggle. |
| `TLG_BARRIER_GUEST_SYNC` | first char `1`/`y`/`t` = on, any other set value = off (default on) | test | Drops barriers between compute dispatches that only exist because of earlier compute writes, until a guest sync packet; 0 = a barrier at every overlap. |
| `TLG_CAPTURE_DIR` | folder path (default `<TLG_GPU_USER_DIR or user>/captures`) | debug | Folder where the frame analyzer writes its frame captures. |
| `TLG_CAPTURE_TRIGGER` | path to a trigger file (default unset = off) | debug | When the file exists at a flip it is deleted and the next frame is recorded: every pass, dispatch, target, shader, texture and the presented buffer. |
| `TLG_COPY_MERGE_KB` | number of KiB (default 64) | test | Largest gap between small buffer copies of the copy-shader HLE that are still merged into one batch. |
| `TLG_DEBUG_MOTION` | `1` = on; unset/other = off | debug | Draws the camera motion vectors as an overlay over the displayed frame. |
| `TLG_DLSS` | `0` = off; unset/other = on (needs the DLSS DLLs) | debug | 0 never loads the DLSS bridge, so DLSS/DLAA/DLSS FG are reported unavailable. |
| `TLG_DLSS_NGX_LOG` | `1` = on, `2` = verbose; unset/other = off | debug | NVIDIA's own DLSS log into the port's log, for checking the integration. |
| `TLG_DRAIN_SLEEP` | `0` = off; unset/other = on (default on) | test | Waiting for the draw pipe to drain sleeps after its spin instead of a yield loop; 0 restores the yield loop for comparisons. |
| `TLG_DRAW_PIPE` | first char `1` = on, other non-empty = off; unset/empty = on with 8+ hardware threads | test | Splits draw recording into two threads (decode stage and recording stage) connected by a packet pipe. |
| `TLG_DUMP_DIR` | folder path (default `out/dump`) | debug | Output folder for the raw image dumps of TLG_DUMP_TRIGGER, TLG_PRESENT_DUMP_TRIGGER and TLG_FRAME_DUMP_TRIGGER. |
| `TLG_DUMP_FRAMES` | number, min 1 (default 8) | debug | How many consecutive frames one TLG_DUMP_TRIGGER dumps. |
| `TLG_DUMP_TRIGGER` | path to a trigger file (default unset = off) | debug | When the file appears (polled every 30 upscaler frames) it is deleted and the upscaler's input, depth, motion and output images are dumped as raw files. |
| `TLG_ENGINE_UPSCALE_DEBUG` | `1` = on; unset/other = off | debug | In engine-upscale mode (SDR only) replaces DLSS/FSR with a plain linear blit of the low-res input, to check the path without the upscaler. |
| `TLG_FAST_READ_FAULT` | `0` = off; unset/other = on (default on) | player | A CPU read fault on memory the GPU did not modify just lifts the protection instead of waiting for the GPU thread. Launcher Advanced (readback) toggle. |
| `TLG_FENCE_FLUSH_MIN_US` | microseconds, 0 = no limit (default 4000) | test | Rate limit for early submits at guest fences other than end-of-pipe: at most one per this many microseconds per thread. |
| `TLG_FG_HUDLESS` | `0` = off; unset/other = on | test | Frame generation gets a copy of the frame without subtitles and hints, so the text does not shake (#159); 0 hands it only the finished frame. |
| `TLG_FG_HUDLESS_HDR` | `0` = off; unset/other = on | test | The HDR part of `TLG_FG_HUDLESS`: the game's HDR draw also runs on the frame from before the interface; 0 turns only this part off. |
| `TLG_FRAME_10BIT` | `0` = off; unset/other = on (default on) | test | The post-process frame is 10-bit (A2B10G10R10) so HDR10 output does not band; 0 uses the swapchain's 8-bit format. |
| `TLG_FRAME_DUMP_TRIGGER` | path to a trigger file (default unset = off) | debug | When the file exists it is deleted and that frame's guest display buffer and presented image are dumped raw to TLG_DUMP_DIR (menus and movies too). |
| `TLG_FRAME_STATS_MS` | milliseconds, >0 (default 5000) | test | Window of the TLG_FRAME_STATS FPS/frame-time log line; bench and scene-check set 1000 for per-second FPS. |
| `TLG_FSR411_DIR` | folder path (default `fsr4_411`, relative to the working folder) | test | Folder with the FSR 4.1.1 shader assets, for the game and tools/fsr4_bench. |
| `TLG_FSR4_DIR` | folder path (default `fsr4_shaders`, relative to the working folder) | player | Folder with the FSR 4 model shaders and weights; the launcher sets it to its own `fsr4_shaders` folder when present. |
| `TLG_FSR4_OPT` | `0` = off; unset/other = on (default on) | test | Loads FSR 4 passes from the `opt/` subfolder (made by tools/fsr4_optimize.sh) when present; 0 always uses the original passes. |
| `TLG_FSR4_PROFILE` | `1` = on; unset/other = off | debug | Creates a timestamp query pool and logs GPU time per FSR 4 pass (v0.7 provider and 4.1.1); fsr4_bench turns it on. |
| `TLG_FSR4_STATS` | `1` = on; unset/other = off | debug | Logs the driver's pipeline statistics for each FSR 4 (v0.7) compute pass when it is created; fsr4_bench sets it with its stats option. |
| `TLG_GAME_MOTION` | first char `0` = off; any other value = on (default on) | test | DLAA / FSR native AA runs on the game's own motion-vector target; 0 disables that path. |
| `TLG_GAME_TRIGGER_CS` | hex shader hash (default `252f2091`) | test | Compute shader at whose dispatch the game-motion AA (or engine-upscale / frame-gen inputs) runs. |
| `TLG_GPU_PROFILE` | `1` = timestamps, `2` = counts only; unset/other = off | debug | 1 logs GPU ms per frame by render pass, dispatch and upscaler every 5 s; 2 logs only draws per pass. |
| `TLG_HDR_POST_VS` | hex shader hash (default `0811cca2`); launcher sets `0` when its flag is unticked | player | Vertex shader after which HDR UI is drawn into the HDR frame (21:9 HDR hint boxes rule); 0 matches no shader, turning the rule off. |
| `TLG_HUDLESS_HDR_PS` | hex shader hash (default `d1884a19`) | debug | The game's last HDR draw, where the HDR frame without interface is made. |
| `TLG_HUDLESS_HDR_TRACE` | number of frames (default 0 = off) | debug | Logs the draw order of this many frames after 600 HDR frames, to find where the interface starts. |
| `TLG_HUDLESS_PS` | hex shader hash (default `f5fe28e2`) | debug | The game's final SDR draw; right after it the frame without interface is copied for frame generation. |
| `TLG_INTERP_INT_FIX` | `1` = on, other set value = off; unset = auto (NVIDIA without barycentrics, e.g. Pascal) | test | Forces the shader recompiler's integer interpolation workaround on or off. |
| `TLG_JITTER_CONTROL` | path to a control file (default unset = off) | debug | File re-read every 0.5 s with draw-index ranges and skip/only/not/halfonly/halfnot shader hashes, map, follow, nomesh, nodecal: live per-draw jitter bisection. |
| `TLG_JITTER_VIEWPORT` | exactly `1` = on (default off) | test | Puts the AA jitter back into the viewport offset (old way) instead of the vertex shader; for A/B of the AMD right/bottom edge band. |
| `TLG_LDS_BARRIERS` | `1` = on, other set value = off; unset = auto (NVIDIA, AMD proprietary, KosmicKrisp) | test | Forces the shader recompiler's shared-memory (LDS) barriers on or off; without them AMD Windows lighting came out in 16x16 blocks. |
| `TLG_MEMORY_PRIORITY` | `1` = on; unset/other = off | player | Enables VK_EXT_memory_priority hints for VMA (RDNA2 idea, PR #172); launcher Debug > Flags sets 1. |
| `TLG_MESH_SET` | `0` = off; unset/other = on (default on) | test | Keeps the per-frame list of jittered meshes in a hash set; 0 uses the slower linear list. |
| `TLG_MOTION_SELECT_LOG` | `1` = on; unset/other = off | debug | Logs each G-buffer vertex shader once with its buffer sizes and whether object motion was selected, to find animated models the size rule misses. |
| `TLG_OBJECT_MOTION_ALL` | `1` = on; unset/other = off | test | Gives every G-buffer draw object motion vectors, without the skeleton / bone-palette gate (old broad path for visual A/B). |
| `TLG_OUTPUT_RES` | `WxH` (default 1920x1080) | test | Start output size of scaled presets; replaced by the menu's output setting at the first frame unless TLG_RENDER_RES is set. |
| `TLG_PARALLEL_WARMUP` | unset/empty/`0` = off; any other value = on | test | Builds pipeline objects of the blocking cache warm-up on worker threads (cores-2, 1 to 6). |
| `TLG_PHOTO_WHITE_NITS` | number >= 50 (default 203) | player | HDR brightness in nits that maps to near-white in the normal (SDR) photo-mode PNG. |
| `TLG_PIPELINE_BINARIES` | code: unset = on, `0` = off; launcher default `0` | player | Uses VK_KHR_pipeline_binary for the pipeline cache and on-demand pipelines; off in this port because it crashes on the NVIDIA 595 driver. |
| `TLG_PIPELINE_BINARY_ISOLATED` | first char `1`/`y`/`t` = on, else off (default off) | test | Together with TLG_PIPELINE_CAPTURE_ONLY: skips the on-demand pipeline-binary start-up and runs the normal pipeline warm-up instead. |
| `TLG_PIPELINE_CAPTURE_ONLY` | first char `1`/`y`/`t` = on, else off (default off) | test | Together with TLG_PIPELINE_BINARY_ISOLATED: skips the on-demand pipeline-binary start-up and runs the normal pipeline warm-up instead. |
| `TLG_PIPE_SPIN_US` | microseconds, >= 0 (default 200 with 12+ threads, else 50) | test | How long the draw pipe's recording stage spins waiting for the next packet before it sleeps. |
| `TLG_PIPE_VERIFY` | number N, 0 = off (default 0) | debug | Every Nth draw-pipe packet carries a register snapshot so the recording stage checks the resource tables did not change after decode. |
| `TLG_POSTFX_PROFILE` | `1` = on; unset/other = off | debug | GPU timestamps around the port's post-process passes, logged periodically. |
| `TLG_PREP_WORKERS` | number 0-16, 0 = no workers (default half the cores, 1 to 8) | test | Count of idle-priority threads that prepare draws (pipeline and resource selection) ahead of the GPU thread. |
| `TLG_PRESENT_ACQUIRE_FENCE` | first char `1`/`y`/`t` = on, any other set value = off (default on) | test | The swap thread waits on a fence for the swapchain image so the present submit does not block the shared graphics queue. |
| `TLG_PRESENT_DUMP_COUNT` | number, min 1 (default 1) | debug | How many consecutive frames one TLG_PRESENT_DUMP_TRIGGER dumps. |
| `TLG_PRESENT_DUMP_TRIGGER` | path to a trigger file (default unset = off) | debug | When the file exists it is deleted and the completed display buffer of scaled presets (UI included) is dumped raw to TLG_DUMP_DIR. |
| `TLG_PRESENT_SKIP_CLEAR` | `0` = off; unset/other = on (default on) | test | Clears the swapchain image only where the blit leaves letterbox bars; 0 clears the whole image and filters the blit linearly, as before. |
| `TLG_PRESENT_THREAD` | `0` = off; unset/other = on (default on) | test | Runs presenting on a separate swap thread; 0 presents on the video-out present thread itself. |
| `TLG_PRESET_FILE` | path to a file holding `preset [output [provider]]` (default unset = off) | test | File read about every 64 frames that switches preset, output resolution and upscaler like the menu does, for scripted live-change tests. |
| `TLG_READBACK_QUEUE` | `auto` (default) / `graphics` / `other` / `none` | test | Picks the second queue for buffer readbacks: second graphics queue, another queue family (AMD path), or none. |
| `TLG_READS_OUT_OF_BRANCH` | exactly `0` = off (default on) | test | Pixel-shader texture reads with automatic level choice move out of per-pixel branches (sky stripes with forced AF on AMD); clear the shader cache when switching. |
| `TLG_RECORDER_TRACE` | `1` = on; unset/other = off | debug | Counts callers that record directly into the command buffer and logs the top 8 (with module) every 2000 calls. |
| `TLG_SCENE_DEBUG` | path to a trigger file (default unset = off) | debug | When the file exists it is deleted and that frame's scene-size proxy resolves and fills are logged. |
| `TLG_SCENE_STENCIL_BITS` | `1` = on; unset/other = off | test | Forces the eight-draw stencil resampler for scene-size depth/stencil proxies even when the driver could blit or lacks stencil export. |
| `TLG_SEM_SPIN` | `1` = on; unset/other = off | player | Timeline semaphore waits poll 8 times with short pauses before the kernel wait (WDDM wake-up latency, PR #174); launcher Debug > Flags sets 1. |
| `TLG_SHADER_BUILD_STATS` | `1` = on; unset/other = off (stats also on with shader_prebuild) | test | Logs a line per shader the game had to translate itself and per cache lookup, to grow and check the shader list. |
| `TLG_SHADER_LAYOUT_CHECK` | exactly `0` = off; else on (default on) | debug | Rejects shader recipes and lists of another layout id; 0 reads them anyway, judged on struct sizes only. |
| `TLG_SHADER_LIST` | file path, or exactly `0` = no list (default `shader-list/shaders.tlgsl` next to the exe or its parent) | test | Shader list used by the shader prebuild. |
| `TLG_SHADER_PREBUILD_DELAY_MS` | milliseconds (default 0) | test | Holds the background shader build back by this long, to test the waits for it. |
| `TLG_SHADER_PREBUILD_ENTRY_S` | seconds 1-3600 (default 30) | test | A build child making no progress on one shader for this long is treated as stopped and restarted after it. |
| `TLG_SHADER_PREBUILD_JOBS` | number > 0, max 32 (default half the CPU threads, 1 to 8) | test | Number of parallel shader build processes in the background prebuild. |
| `TLG_SHADER_PREBUILD_PARENT` | process id (set by the game itself, Linux) | debug | Internal: the game passes its pid to each build child, which exits if its parent already changed (game ended before the build began). |
| `TLG_SHADER_PREBUILD_RESTART` | exactly `0` = off; else on (default on) | test | A build child that crashes or hangs is started again after the shader it stopped on; 0 lets its share stay unbuilt. |
| `TLG_SHADER_PREBUILD_WAIT_S` | seconds 0-3600 (default 120) | test | Longest time the pipeline warm-up (and other callers) wait for the background shader build before going on. |
| `TLG_SHADER_RECIPES` | first char `0` = off; else on (default on) | test | Uses the `<serial>-recipes` cache folder of recorded shader recipes; 0 turns recipes off (also off with archived cache or direct memory access). |
| `TLG_SHADER_STORE_FILL` | first char `1` = on, other non-empty = off; unset/empty = same as TLG_SHADER_STORE_LOOKUP | test | Before building a new permutation of a known program, adds that program's other permutations from the shader cache. |
| `TLG_SHADER_STORE_LOOKUP` | first char `1` = on, other non-empty = off; unset/empty = on when shader_prebuild is on | test | A program the game meets that no pipeline key loaded is looked up in the shader cache before translating it. |
| `TLG_SKY_PS` | comma-separated hex shader hashes (default `5fce13a4,097006b3`) | test | Pixel shaders of the sky / game motion pass (one per sky kind) where the game's motion target is taken and the jitter control file is read. |
| `TLG_SQUARE_PASS` | `0` = off; unset/other = on (default on) | test | Second draw that squares self-scaled MIN/MAX blends (GNM blend emulation); 0 skips it. |
| `TLG_STAGING_KEEP_MB` | number of MB (default 512) | test | Staging ring blocks kept and never trimmed when idle. |
| `TLG_SUBMIT_DRAWS` | number of draws, 0 = off (default 0) | player | Submits piled-up work early when this many draws were recorded before a new render pass begins (PR #174); launcher Debug > Flags sets 1024. |
| `TLG_TAA_DIAGNOSTICS` | number clamped 1-3 when set; unset = off | debug | Port TAA debug output: 1 diagnostics image, 2 shows the current frame, 3 the reprojected history; also adds TAA history to TLG_DUMP_TRIGGER dumps. |
| `TLG_TEXPACK_BUDGET_MB` | number of MB, 0/unset = driver budget | test | The texture pack acts as if the GPU memory budget were this size, to see what a smaller card would do. |
| `TLG_TEXPACK_LOG` | any value = on (even `0`); unset = off | debug | Logs every texture-pack texture loaded and each missed texture (256 px wide or more) once. |
| `TLG_TEXPACK_TINT` | any value = on (even `0`); unset = off | debug | Swaps red and blue of pack colour textures so replaced textures are visible on screen. |
| `TLG_TEXPACK_VMA` | any value = on (even `0`); unset = off | debug | Every 10 s logs VMA allocated vs block memory and the pack's resident size, to see if freed pack images return memory. |
| `TLG_TEXTURE_HELPER` | first char `1` = on, other non-empty = off; unset = off | test | Spinning helper thread that binds textures for draws; measured neutral, so opt-in. |
| `TLG_UI_LOG` | any value = on (even `0`); unset = off | debug | Counters for the UI position sniff and the 21:9 HUD edge rule, logged. |
| `TLG_UI_TRIGGER_VS` | hex shader hash (default `34e8a281`) | test | Vertex shader that marks the start of UI/movie drawing for the upscaler (scene work done for the frame). |
| `TLG_UPSCALE_BEFORE_CS` | hex shader hash (default `9a9cf8a9`) | test | Compute shader before which the generic FSR 3.1 path runs on scene colour. |
| `TLG_UPSCALE_PS` | hex shader hash (default: found at run time) | test | Engine-upscale mode (TLG_RENDER_RESOLUTION): the game's PS_Upscale pixel shader that DLSS/FSR/XeSS replaces. |
| `TLG_VK_FAULT` | first char `1` = on; else off | debug | Enables VK_EXT_device_fault to report which GPU draw faulted on a device lost; launcher Advanced logging / Debug > Flags sets 1. |
| `TLG_WARN_META_TEXTURE` | any value = on (even `0`); unset = off | debug | Logs a warning when a shader samples a texture address that is GPU metadata (costs a hash lookup per texture per draw). |
| `TLG_WAVE64_STAGES` | `1` = on; unset/other = off | player | Requests 64-wide subgroups only for stages the driver lists as supporting it (fixes a validation error on RDNA2/3, PR #173); launcher Debug > Flags sets 1. |
| `TLG_XESS` | `0` = off; unset/other = on (needs libxess.dll, Windows) | debug | 0 never loads XeSS, so it is reported unavailable. |

## Launcher, build and packaging

Read by the launcher, build.sh and the packaging and test scripts, not by the game itself.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_BUNDLED_VK_DRIVER_FILES` | colon-separated ICD json paths (default unset) | build | Becomes VK_DRIVER_FILES (after a found host NVIDIA ICD) unless VK_DRIVER_FILES/VK_ICD_FILENAMES are set; set by the packaged Linux launch. |
| `TLG_DATA_DIR` | path (default $XDG_DATA_HOME/tlg or ~/.local/share/tlg) | player | AppImage data folder; tlg_vulkan.py keeps its NVIDIA ICD symlink cache there. |
| `TLG_DERIVED` | comma-separated variable names (written by the launcher, currently TLG_RENDER_RESOLUTION) | player | Internal: on "Apply and restart" these variables are removed so the launcher derives them again. |
| `TLG_FPS` | 30 \| 60 \| unlocked (launcher's frame_rate, default 30) | test | Launcher: frame-rate mode of the launch; wins over the launcher setting. Picks the engine frame-rate patches. |
| `TLG_FPS_PATCHES` | comma-separated patch names; unknown ignored; empty = mode's own list | test | Replaces the frame-rate mode's eboot patch list, for measurements. |
| `TLG_FSR4CAP_SHELL` | any non-empty value (script sets 1 itself) | build | Tells tools/fsr4cap/build_assets.sh it already runs inside its nix-shell, so it does not re-enter. |
| `TLG_FSR4_MODELS` | space-separated models (default `native quality balanced performance ultraperf drs`; packages use `native`) | build | Which FSR 4 v07 models fetch_fsr4_assets.sh downloads. |
| `TLG_FSR4_TIERS` | space-separated tiers (default `1080 2160`) | build | Which FSR 4 output-size tiers fetch_fsr4_assets.sh downloads. |
| `TLG_GAME_DIR` | path (default: game folder setting) | player | Overrides the game folder; tlg_run always honours it, the Tk launcher only under RecompLauncher (which sets it). |
| `TLG_INSTALL` | path (unset: --install is required) | test | Scene check (tools/scene-check): default game install folder when --install is not given. |
| `TLG_IN_NIX_SHELL` | any non-empty value (script sets 1 itself) | build | Tells build.sh it already re-ran inside nix-shell. |
| `TLG_LTO` | CMake bool ON/OFF (default OFF on Windows/MSYS2, ON on Linux) | build | Passed to CMake as -DTLG_LTO: link-time optimization of the GPU library. |
| `TLG_MODS_CONFIG` | path (default <user dir>/mods.json) | test | File holding which cheat mods are enabled or disabled. |
| `TLG_NGS2` | native \| hle (set by the launcher) | player | Audio mixer: the port's own mixer (hle) or the console's firmware module (native). TLG_NGS2=hle before launch also turns native audio off. |
| `TLG_NVIDIA_LIB_DIR` | path (default unset) | player | Extra folder searched first for the host NVIDIA Vulkan driver library by the Linux package. |
| `TLG_PACKAGE_NAME` | name (default $PORT_SLUG-linux-x86_64 / $PORT_SLUG-windows-x86_64) | build | Name of the package folder and archive made by packaging/*/package.sh. |
| `TLG_PGO` | generate \| merge \| use \| off (default: use when pgo/tlggpu.profdata exists) | build | build.sh: profile-guided build of the GPU library (instrumented build, merge profiles, or use them). |
| `TLG_REQUIRE_DLSS` | any non-empty value (default unset) | build | Packaging fails if the DLSS bridge/runtime is missing from out/ (used by CI). |
| `TLG_RESOLUTION` | WxH (launcher's resolution, default 1920x1080) | test | Launcher: render and output size of the launch; wins over the launcher setting. Picks the resolution patch. |
| `TLG_SKIP_LOGOS` | exactly `1` = on (default off) | test | Patches the eboot to skip the start logos, like --skip-logos/skip_logos; set by benchmark, scene_check and grip-replay. |
| `TLG_SPEC_HIDDEN` | space-separated module names (required) | build | Hidden imports for the PyInstaller-frozen launcher (packaging/launcher.spec). |
| `TLG_SPEC_ICON` | .ico path (optional, Windows) | build | Icon of the frozen launcher executable. |
| `TLG_SPEC_NAME` | name (required) | build | Name of the frozen launcher executable. |
| `TLG_SPEC_ROOT` | path to port/ (required) | build | Root folder PyInstaller freezes the launcher from. |
| `TLG_SPEC_TK` | file name (required) | build | Launcher script under launcher/ that PyInstaller freezes. |
| `TLG_TAIL_CLIMB_FIX` | 1/true/yes/on, any case (default off in code; launcher sets 1) | player | Applies the tail_climb_fix eboot patches (DeformableBridge SolveMove, PR #171) against stutter and sliding on Trico's tail. Debug > Flags, ticked. |
| `TLG_TEST_NO_GPU` | any non-empty value (default unset) | build | `build.sh --test` skips CMake tests that need a GPU (ctest -LE gpu), for CI. |
| `TLG_TEXPACK_KIT_URL` | URL or local folder (default github.com/tabnul/ps4-texturepack-generator/releases/download/kit-v1) | test | Where the texture-pack builder downloads its kit from. |
| `TLG_LAUNCHER_XIM` | 1 / 0; unset = automatic | player | The Tk launcher's X input method (XIM): on to type with an input-method engine (Chinese, Japanese, Korean) in its fields, off for a fast start. Automatic: on only when the desktop has such an engine set up (GNOME input sources, ibus preload engines, fcitx profile; not known: off on Wayland, on on X11). With ibus behind XWayland, XIM held the window back for about a minute (launcher/input_method.py). |
| `TLG_USER_DIR` | path (default: pointer file, else <port>/user) | player | Data folder for saves, tlg.ini, mods and caches; wins over the pointer file; tests set it. |
| `TLG_VULKANINFO` | program (default `vulkaninfo`) | debug | vulkaninfo program used for VRAM heaps, the report page and --vulkan-info. |
