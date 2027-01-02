# TLG_* switches

Every `TLG_*` environment variable the game, the launcher and the build scripts read, one row each.
Players set most of them through the launcher; the rest are for tests, debugging and builds.

**Kind:** `player` = a launcher or menu choice ends up here; `test` = benchmarks, A/B tests and
scripted runs; `debug` = logs, dumps and hunting one bug; `build` = build and packaging scripts.

**Values:** what the code accepts, with the default in brackets. Where a switch only checks that the
variable exists, any value (even `0`) turns it on; the row says so.

**Adding a switch?** Add its name to `arico/diag/switch_names.inc` and read it with `Core::Diag` (`arico/diag/switch_reader.h`),
or in C and `platform/` with `platform/switches.h`; nothing else may read the environment. Then add its row here, in its section, sorted by name. `tests/test_switches_doc.py`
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
| `TLG_AUDIO_STATS` | set to any value = on, even `0` (default off) | debug | Logs audio port timing and how long each audio decode batch takes (a slow batch stalls the game). |
| `TLG_AUDIO_TRACE` | value starting with `1` = on (default off) | debug | Logs sound file opens, failed sound reads, decoder setups and failed decode jobs (first 400), to find missing game sounds. |
| `TLG_BIND_GUARD` | 0 = off, 1 = fix, other numbers = log only (default 1) | debug | Load-crash guard: asks the render thread to refresh a job's bindings again so it never binds freed memory; launcher Debug > Flags can turn it off. With the new engine it runs since 2026-12-25 (issue 59). |
| `TLG_BOY_LOST_AGAIN` | `0` = off (on) | debug | "No soldier sees the boy any more" is said again once a second while it is true, so that a lost message does not leave him in his emergency pose. |
| `TLG_CLOBBER_RED_ZONE` | bytes; 1 = 128, 2..65536 as given, else off (default off; Linux only) | test | After each handled fault, zeroes that many bytes below the game's stack pointer, to reproduce the Windows red-zone corruption on Linux. |
| `TLG_CPU_CHECK` | `0` = skip (default on) | debug | `0` skips the start-up check that the CPU has the instruction sets the game code needs. |
| `TLG_DIRECT_WAIT` | `1` = on (default off) | speed | The game's semaphores and event flags sleep and wake on a word (WaitOnAddress / futex); the wake comes after the unlock. Needs `TLG_SEMA_FAST`. With a graphics card of its own, 12 or more processor threads and none of `TLG_DIRECT_WAIT`, `TLG_HAVOK_SPIN_US` and `TLG_MUTEX_LOOKS` set, the semaphores alone sleep on a word by themselves. |
| `TLG_DMEM_MB` | MiB, 5056..16384; outside that or unset = 5056 | player | Direct memory size reported to the game; set by the launcher when the larger graphics heap is applied. |
| `TLG_FILE_DIRECT` | value starting with `1` = on (default off) | test | Game file reads go straight into the game's buffer, falling back to the bounce buffer on a fault or short read. |
| `TLG_FREEZE_REPORT_SECONDS` | seconds, 0 = off (default 10; only with the GPU on) | debug | After that many seconds without a new frame, writes every thread's wait, position and call stack to the log. |
| `TLG_GAME_NOTES` | value starting with `0` = off (default on) | debug | Turns known-harmless game console errors (unshipped shader cache variants) into one info note per name; 0 writes the game's text unchanged. |
| `TLG_GPU_ID` | graphics card index; unset or negative = automatic (default -1) | player | Which graphics card the game uses (index in Vulkan's list); set by the launcher when a card is chosen. |
| `TLG_DISPLAY` | monitor name as SDL gives it; unset = the main display (unset) | player | The monitor the game opens on (launcher: Video > Monitor; `tlg-pad-tool --displays` lists the names). A monitor that is not connected falls back to the main display with a log line. |
| `TLG_DISPLAY_INDEX` | index in SDL's display list; unset or negative = none (unset) | player | With `TLG_DISPLAY`: picks between two monitors of the same name; used only while the display at that index still has that name. |
| `TLG_HAVOK_SPIN_US` | microseconds (default 50 with a graphics card of its own and 12 or more processor threads, else 0) | speed | How long a physics thread (hkSemaphore) stays awake before it sleeps: between the parts of a step the next work comes within tens of microseconds. Live: `/test_delay?havok_spin=`. |
| `TLG_HOOK_MAP` | `1` = on (default off) | debug | The log says which address of ours belongs to which hook (for profiles). |
| `TLG_IMPORT_TRACE` | number n; non-number or <= 0 = 50; empty/unset = off | debug | Logs the first n calls of each system import (name, first four arguments, caller), to see what precedes a crash. |
| `TLG_INPUT_TIMING` | `0` = off (default on) | player | Keeps button and stick hold counts at 30 FPS timing at any frame rate; a toggle on the Qt launcher's Fixes screen. |
| `TLG_ISA_REWRITE` | `0` = never, `1` = every set, or a list (`movbe,bmi1,lzcnt`) (default: only the sets the CPU lacks) | test | Which CPU instruction sets get rewritten in the game code; the launcher also reads it to decide whether to build the rewrite table. |
| `TLG_JAPANESE_FALLBACK` | exactly `1` = on (default off) | player | Hides the French root text archives so the EU game shows Japanese text; set by the launcher when Japanese is chosen. |
| `TLG_KEY_MAP` | comma list `<ps4 button>=<key or mouse name>`, `\|` for several, `none` (default: tlg.ini key_map) | player | Keyboard and mouse button remap; overrides tlg.ini's key_map and is shown on the in-game controls page. |
| `TLG_LANGUAGE` | PS4 language number (default 1 = English US) | player | System language the game sees; set by the launcher from the chosen language. |
| `TLG_MENU_CONFIRM` | `circle` = Circle confirms; anything else = Cross (default) | player | Which button confirms in system dialogs; set by the launcher from its menu_confirm setting. |
| `TLG_MINIDUMP` | `0` = off (default on; Windows only) | debug | On a crash, writes a small dump file to user/crashes (newest 5 kept) and names it in the log. |
| `TLG_MODS_DIR` | folder path (default: user folder/mods) | player | Mods folder the launcher scans for cheat/patch XML files; the game reads it only for TLG_MOD_TRACE. |
| `TLG_MOD_TRACE` | value starting with `1` = on, needs TLG_MODS_DIR set (default off) | debug | Logs the first 32 game file opens that land inside the mods folder. |
| `TLG_MOTION` | `off` = real sensors off (default on) | player | `off` ignores the controller's real gyro and accelerometer; the simulated tilt still works. |
| `TLG_MOTION_BUTTON` | SDL gamepad button name (default `misc1`) | player | Button that toggles sensor mode (simulated tilt/shake from the stick); only used with TLG_SENSOR_MODE=1. |
| `TLG_MOUSE_LOG` | value starting with `1` = on (default off) | debug | Logs the stick and button input the game gets from the mouse. |
| `TLG_MOUSE_TEST` | value starting with `1` = on (default off) | test | Plays an 8 s loop of synthetic mouse motion, clicks and wheel notches through the real input path, and logs it. |
| `TLG_MUTEX_LOOKS` | number of looks (default 300 where `TLG_HAVOK_SPIN_US` is 50 by itself, else 0) | speed | How often a thread looks at a taken mutex of the game (one pause each) before it sleeps. Live: `/test_delay?mutex_looks=`; semaphores that sleep on a word: `/test_delay?sema_direct=1`. |
| `TLG_NEW_ENGINE` | `0` = off, else on (default on) | test | The new engine for the game step (`arico/systems/new_engine`): our own scheduler runs the game's jobs and starts the tasks of a step. `0` runs the step the game's own way, to find out where a fault comes from. Report: `/new_engine` on the debug server. |
| `TLG_NE_PARTS` | sum of `1` = places, `4` = slices, `32` = bodies around the physics, `64` = scripts, `128` = draw batches, `256` = AI, `512` = animation, `1024` = materials, `4096` = Trico's movement modules and the errands of the game's helper thread (`/new_engine?modules=`: 1 errands on our workers, 2 clip variables remembered, 4 rotation logarithm, 8 surfaces around Trico, 16 Trico's four paws beside each other; all on by default), `8192` = the boy's late step (`/new_engine?late=`: 1 ray batches, 2 two shape casts side by side), `16384` = waits (lock retries of 100 us look again after 2, 4, 8 ... us, `/new_engine?retry_first_ns=`), `65536` = a character's step after the physics (`/new_engine?after=`: 1 skins with one walk and shared out, 2 the limp body blended into the pose; check `after_check=1`), `1048576` = our own loop for the game's scripts (default 1144805 = all of them) | test | New engine: which parts are on besides scheduler and plan. 1: one flat list of all objects, only what changed; 4: the walks over the bodies before and after the physics in portions for free threads; 32: the bodies before and after the physics shared out by our own workers instead of the game's jobs, and the flat list also at the end of the physics; 64: the scripts read and write the game's objects without the game's detour over the list of all names, and without the clock reads of its statistics. Live: `/new_engine?parts=`, `/new_engine?script_check=1` compares every answer with the game's own. 128: the draw batches of SceneDraw are made by all free threads, the same bytes as before (`/new_engine?scene_check=1` compares). 1024: the constants of the materials are written only when they change (PrepareMaterial); check: `/new_engine?material_check=1`. `1048576`: the rare commands run in a copy of the game's loop; `/new_engine?machine_check=1` compares every command, slow; `machine_count=1` counts them. |
| `TLG_NE_SPIN_US` | microseconds (default 10) | test | New engine: how long a thread without work stays awake while a step runs; 0 = asleep at once. Live: `/new_engine?spin=`; the main thread's seat alone: `/new_engine?main_spin=`. |
| `TLG_NE_STEP_TIME` | `1` = on (default off) | debug | Times every game step, also with the new engine off (`/new_engine?lengths=1`), and the parts of SceneDraw (`/new_engine?scene=1`). |
| `TLG_NGS2_CUSTOM` | mute \| nodelay (default unset = normal) | debug | Sound mixer: chorus/delay buses are silent (mute) or play the chorus only (nodelay). |
| `TLG_NGS2_DELAY_TYPE` | 0 (default unset = delay per channel) | debug | Sound mixer: `0` = the delay effect works on a mono mix instead of per channel. |
| `TLG_NGS2_DIAG` | 1 = on, needs TLG_NGS2_LOG=1 (default off) | debug | Sound mixer: every 5 s one line per playing voice and bus with levels, filters and ports. |
| `TLG_NGS2_KEEP_FILTERS` | 1 = on (default off) | debug | Sound mixer: a new sampler setup keeps the voice's old filters. |
| `TLG_NGS2_LOG` | 1 = on (default off) | debug | Sound mixer: logs unknown parameters, decoder errors and a summary every 30 s. |
| `TLG_NGS2_REVERB` | pass \| mute (default unset = normal) | debug | Sound mixer: reverb buses pass their input through unprocessed (pass) or are silent (mute). |
| `TLG_NGS2_SWITCH` | file path (default unset = off) | debug | Sound mixer: a file read twice a second with `reverb=` and `custom=` words, to switch TLG_NGS2_REVERB and TLG_NGS2_CUSTOM while playing. |
| `TLG_NGS2_TRACE` | file path (default unset = off) | debug | Records how the game drives the native NGS2 sound library (creates, voice parameters, buffer layouts) into a summary file. |
| `TLG_NGS2_TRACE_WAV` | file path, needs TLG_NGS2_TRACE (default off) | debug | Also writes the first render buffer (the mastered mix) as a float WAV file. |
| `TLG_NGS2_USERFX` | 0 = off (default on) | debug | Sound mixer: `0` = do not call the game's own effect handlers. |
| `TLG_NGS2_WAV` | file path (default unset = off) | debug | Sound mixer: writes the first render buffer as a float WAV file. |
| `TLG_PAD_FILE` | file path (default unset = off) | test | Scripted input: button names, stick values and motion tokens in this file are held while listed; re-read when it changes. |
| `TLG_PAD_GUID` | SDL controller GUID, or `auto`/empty (default `auto`) | player | Only this controller is read, others ignored; set by the launcher's Controller page. |
| `TLG_PAD_MAP` | comma list `<ps4 button>=<SDL gamepad button>`, `\|` for several, `none` (default: built-in layout) | player | Gamepad button remap; set by the launcher from its pad_map setting. |
| `TLG_PAD_RECORD` | file path (default unset = off) | test | F9 starts and stops recording the pad state with timestamps into this file. |
| `TLG_PAD_REPLAY` | file path (default unset) | test | Plays back a TLG_PAD_RECORD recording once the token `replay` appears in TLG_PAD_FILE. |
| `TLG_PHYSICS_ROUNDS` | `1` = one round while a step is not longer than 1/60 s and the game is not in slow motion, else as the game: `2` (default) | test | How often the physics world looks for contacts and is solved in one step. The game does it twice, each time for half the step: at 30 FPS 1/60 s each. The solver's small steps stay the same in number and length. Live: `/new_engine?rounds=`. |
| `TLG_RED_ZONE_REWRITE` | `0` = off, `1` = on (default on Windows, off on Linux) | test | Protects data the game keeps just below its stack pointer from Windows' fault handling (#29, #41); the launcher reads it to build the table. |
| `TLG_REINIT_LOCK` | 0 (or any non-number) = off, 2 = without the seven builds in the refresh, as before 2026-12-25 (default 1 = all) | debug | #19 load-crash fix: one lock around a buffer re-init and the render thread's rebuild of it; launcher Debug > Flags can turn it off. |
| `TLG_RESTART_COMMAND` | command line (default unset = no restart) | player | Command the game runs to restart itself (settings needing a restart, end credits); set by the launcher, empty in benchmarks so the game exits instead. |
| `TLG_SEMA_FAST` | value starting with `0` = off (default on) | debug | #41 fast semaphores: each has its own lock and an ID table; launcher Debug > Flags can turn it off. |
| `TLG_SENSOR_MODE` | value starting with `1` = on (default off) | player | Allows sensor mode, where L3+R3 or TLG_MOTION_BUTTON toggles stick-driven tilt and shake for motion prompts. |
| `TLG_STICK_DEADZONE` | fraction 0..0.5 (default 0.10) | player | Stick dead zone against drift; rest of the range is rescaled; set by the launcher from its stick_deadzone percent. It is the whole dead zone: the game's own 25 % is taken out where the sticks are handed to the game (issue 351). |
| `TLG_STICK_DEADZONE_RIGHT` | fraction 0..0.5 (default: same as TLG_STICK_DEADZONE) | player | Separate dead zone for the right stick; set by the launcher. |
| `TLG_VKB_COMPUTE_THREAD` | `3` by itself (default with 12 or more processor threads, else `0`: on while the drawing thread works more than 88 % of the time, off again below 82 %), `0` off, `1` on | speed | Runs of compute work are found and made into jobs on a thread of their own (`arico/vk/vk_dispatch_thread.h`); the drawing thread only copies their state. Live: `/test_delay?compute_thread=`; counters: `/stats` device_dispatch.thread. How long it looks for work before sleeping (pause iterations, default 2000): `/test_delay?compute_spin=`. |
| `TLG_VKB_QUESTION_FIRST` | `0` = off, `1` = on (default: on, off with `TLG_NEW_ENGINE=0`) | test | The game's physics question goes to the graphics card in front of the picture work that is not sent yet, as on the console's second queue, so the next step waits less for the answer. Goes the usual way when older physics work or a first upload is not sent yet; the log warns if it ever shares memory with work it passed. Live: `/test_delay?question_first=`. |
| `TLG_VKB_QUESTION_LANE` | `0` / `1` (default `1`, `0` with `TLG_NEW_ENGINE=0`) | test | Is the physics question's own compute queue made (`TLG_VKB_QUESTION_WAYS` bit 64 needs it). |
| `TLG_VKB_QUESTION_PRIORITY` | `0` (default), `1`, `2` | test | The physics question's own queue on the card (`TLG_VKB_QUESTION_WAYS` bit 64): 1 it goes before the picture's work (high), 2 before everything (realtime). Refused by the system = as the others, said in the log. Read once, when the device is made. |
| `TLG_VKB_QUESTION_WAYS` | bits (default 2681 with `TLG_VKB_QUESTION_FIRST`, 19069 with a card of its own and 12 or more processor threads, 2617 on a card inside the processor, else 0) | test | How the physics question goes first. 1: its jobs are recorded while the game still asks; 4: its thread watches for the end instead of sleeping; 8: the jobs of one group (rays, boxes) run together on the card, as on the console; 16: the call that shows a picture gives way (0.3 ms at most); 32: only the filled part of the result lists is copied back; 64: over a compute queue of its own, beside the picture; 512: its go does not wait for the drawing passes our helper threads still prepare; 2048: old command buffers are freed after the send; 16384: it goes past open runs of the compute thread (needs 1). Live: `/test_delay?question_ways=`; `/test_delay?question_check=1` works every question out twice and compares the hits. How long `vkb:Question` looks for the next job before sleeping (pause iterations, default 20000): `/test_delay?question_spin=`. |
| `TLG_WAIT_NAP` | `1` = on (default), `0` = off, other numbers = microseconds awake first | speed | The game's two waits for the render thread's frame data (the frame post and SceneDraw) sleep while the end is not near, by the length of the last waits, instead of keeping a whole core busy: at 30 FPS 39 % less processor time for the same pictures. Live: `/test_delay?wait_nap=`. |
| `TLG_WALK_STICK` | fraction 0.1..1 (default 0.5) | test | How far the move keys push the left stick while the walk key (default Left Ctrl) is held (issue #154). |
| `TLG_STOP_REPORT_MS` | milliseconds, 0/unset = off | debug | Logs every thread's state when no frame comes for that long, and again at 2, 4 and 8 times it; launcher Advanced logging sets 250. |
| `TLG_STRICT_HANDLES` | set to any value = on, even `0` (default off; Windows only) | debug | Makes Windows report any use of a closed or invalid handle as a crash. |
| `TLG_TEST_CRASH` | seconds (default unset; Windows only) | test | Crashes the game on purpose after that many seconds, to test the crash report and dump file. |
| `TLG_POWER_THROTTLING` | `1` = keep Windows' default (default: power throttling off for the game) | test | Windows only. By default the game opts out of Windows power saving (EcoQoS: low clocks, efficiency cores), issue #169. `1` lets Windows throttle it again, for an A/B run. |
| `TLG_PROCESS_PRIORITY` | `normal` / `0`, `above` (default), `high` | test | Windows only. The game's process priority class for the CPU and the GPU (D3DKMT scheduling class), issue #169; from bloodborne_pc (@deadinside28). `normal` = Windows' default. |
| `TLG_THREAD_PRIO` | value starting with `1` = on (default off) | test | Lowers the host priority of game threads whose PS4 priority is below normal; never raises it. |
| `TLG_TRACE_FRAME` | frame number, counted from the start of the game (default 0 = off) | debug | Records that one frame into `log/arico_frame_<number>.trace`, for `tlg-replay` (`tools/replay/README.md`). |
| `TLG_TRACE_SEMA` | set to any value = on (default off) | debug | Logs every blocking semaphore wait, for deadlock hunting (capped at 2000 lines with TLG_VERBOSE_LOG). |
| `TLG_TRIGGER_THRESHOLD` | fraction 0.02..0.9 (default about 0.12) | player | How far L2/R2 go down before they count as pressed; set by the launcher from its trigger_threshold percent. |
| `TLG_TROPHY_TEST` | `next` or a trophy number (1 = first); other text = next (default unset) | test | Unlocks one trophy 20 s after start into a separate trophies_test.txt; launcher Debug > Flags can set `next`. |
| `TLG_VERBOSE_LOG` | number; nonzero = on (default 0) | debug | Detailed runtime logging (file opens, semaphore timeouts and more). |
| `TLG_WAIT_STATS` | value starting with `1` = on (default off) | debug | Counts what each thread spends blocked in marked waits and logs a summary every 5 s. |
| `TLG_AUTO_START` | `0` = off, any other value = on (default off; on with `TLG_HEADLESS`) | test | Presses Cross on the title and menu screens until Continue is chosen. The launcher's auto_continue setting sets it to `1`. |
| `TLG_AUTO_START_GAP` | ms > 0 (default 2500) | test | Time between the auto-start Cross presses. |
| `TLG_AUTO_START_LIMIT` | seconds > 0 (default 300) | test | Auto start gives up after this long. |
| `TLG_GAME_STEP` | `raw` \| `auto`; anything else = the game's own step (default; the launcher sets `raw` for Unlocked and `auto` for 120) | player | `raw` moves the world by the real frame time; `auto` uses the game's step while it holds the frame rate and the real time below it. |
| `TLG_GAME_STEP_AVG` | N, 1..8 (default 3) | test | The shared game step is the average of the last N raw steps; `1` = the raw step. |
| `TLG_PLANT_WIND_STEP` | `0` = off, else on (on) | test | Above 30 FPS: ivy, leaves and other plants move in the wind at their 30 FPS speed (leaf animation, wind smoothing, fade). A workaround on the game's per-frame steps; changes nothing at 30 FPS and below. Off = the game's own steps, too fast at high frame rates. |
| `TLG_WIND_SMOOTH_STEP` | `0` = off, else on (on) | test | Above 30 FPS: how fast meshes and gusts follow a change of the wind is kept at the 30 FPS speed. A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_PARTICLE_RATE_STEP` | `0` = off, else on (on) | test | Above 30 FPS: the speed particles gain near Trico and how long their swing lasts are kept at the 30 FPS speed. A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_FUR_RATE_STEP` | `0` = off, `log` = on and log the step and factor once a second, else on (on) | test | Above 30 FPS: how fast Trico's feathers bristle is kept at the 30 FPS speed (the part the processor sets). A workaround on the game's per-frame values; changes nothing at 30 FPS and below. Also switches the same corrections inside the game's four feather programs. |
| `TLG_FORCE_SEND_STEP` | `1` = on (default off) | test | Above 30 FPS: the blood, dirt and water that hits, steps and splashes leave on fur and grass per frame are brought to the 30 FPS amount per second. Off until a game run shows that no sender of the game is made for a single frame: such a mark would get weaker. The log tells it ("Frame counts: check, force sender ..."). A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_LIGHT_VOLUME_STEP` | `0` = off, else on (on) | test | Above 30 FPS: how long the last light volumes (light shafts, fog) stay in the new one is kept at the 30 FPS time. A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_WET_FADE_STEP` | `0` = off, else on (on) | test | Above 30 FPS: surfaces get wet and dry at their 30 FPS speed. A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_GRASS_RATE_STEP` | `0` = off, `log` = on and log the step and factor once a second, else on (on) | test | Above 30 FPS: how long grass sways, how fast the wind moves it and its fade with the distance are kept at the 30 FPS speed (the part the processor sets). A workaround on the game's per-frame values; changes nothing at 30 FPS and below. Also switches the same corrections inside the game's grass program. |
| `TLG_EDGE_FOLLOW_STEP` | `0` = off, else on (on) | test | Above 30 FPS: the point Trico follows along an edge moves at most as fast as at 30 FPS. A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_BAT_FLIGHT_STEP` | `0` = off, else on (on) | test | Above 30 FPS: bats turn, get pushed (by floors and ceilings, or at random), slow down, swoop and lean into turns as much per second as at 30 FPS. A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_WARP_WAIT_STEP` | `0` = off, else on (on) | test | Above 30 FPS: Trico's area sensors stay off after a warp for as long as at 30 FPS (10 frames, a third of a second). A workaround on the game's per-frame values; changes nothing at 30 FPS and below. |
| `TLG_HEADLESS` | any value except empty or `0` = on (default off) | test | Hidden window that never takes focus; implies auto start. The launcher clears the restart command. |
| `TLG_HRTIMER_CENSUS` | `1` = on (default off) | debug | Census of short high-resolution timer waits per thread, logged every 4096 waits. |
| `TLG_JOB_BLOCKED_SLEEP` | `1` = on, `0` = off (default: on with the integrated engine preset, else off; launcher debug flag "Workers sleep while blocked", ticked by the Steam Deck entries) | player | When only parked jobs are left, one worker watches and the others sleep. Slower on a desktop PC; on the Steam Deck about +14% FPS on average (processor and graphics share one power budget). Use with `TLG_SR2_EDGE`. |
| `TLG_SR2_EDGE` | `1` = on, `0` = off (default: as `TLG_JOB_BLOCKED_SLEEP`, off with the new engine; launcher debug flag "Trico attachment order", ticked by the Steam Deck entries) | player | By @thearturord: makes Trico's attachment step wait until the game has reset its item table, so sleeping workers (`TLG_JOB_BLOCKED_SLEEP`) cannot change the order. |
| `TLG_LOG` | comma list `<category>:<level>`, categories CP, RASTER, UPLOAD, IMAGE, BUFFER, GEN, HOOK, GATE, PRESENT, GPU, RUNTIME, SAVE or ALL; levels error, warn, info, trace (default: every category warn) | debug | Log level per category of the renderer's own log (e.g. `GEN:trace,ALL:info`). |
| `TLG_PAD_REPLAY_AFTER` | `<event text>@<ms>` (default unset) | test | The pad replay starts that many ms after the first timeline event containing the text, instead of waiting for `replay` in TLG_PAD_FILE. |
| `TLG_PAD_REPLAY_SYNC` | timeline file of the recording (default unset = off) | test | Keeps the replay clock in step with the recorded run: at each recorded cutscene or scene event the replay time is set to the recorded time. |
| `TLG_PAD_TIMELINE` | file path (default: `<TLG_PAD_RECORD>.timeline.txt` when recording, else off) | test | Writes the game's scene, cutscene and fade events plus F9 presses and replay start, one per line with times, for pad record and replay. |
| `TLG_TRICO_BEFORE_DELAY_US` | microseconds (default none) | debug | When the engine's own just-before task runs, it busy-waits this long first, to test a timing race. |
| `TLG_TRICO_BEFORE_SKIP` | comma list of parts `a,b,c,d,f,g,h,j` (default none) | debug | Leaves out those parts of our just-before task. |
| `TLG_TRICO_PHYSICS_VERIFY` | comma list of `after`, `anim`, `gather`, `before`, or `all` (default off) | debug | The engine's own task runs, and hooks compare our result with it on the same state. |
| `TLG_INPUT_STICK_LOG` | `1` = on (default off) | debug | Logs the stick run counters the input update keeps at the 30 Hz pace. |
| `TLG_WIND_STEP` | `0` = off (default on) | debug | Wind on plants, grass and meshes with bones, and on particles near Trico, moves at the 30 FPS pace above 30 FPS (corrections by tabnul). Also off with `TLG_FRAME_COUNTS=0`. Live: `/test_delay?wind_step=`; counters: `/stats` game_time.wind_step. |

## Settings, menu, Lua and overlay

Most of these override a tlg.ini key for one launch; the in-game menu and the launcher set the same keys.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_BUTTON_ICONS` | `playstation`/1, `xbox`/2, `keyboard`/3, else 0 (0 = follow the device used last) | player | Overrides tlg.ini `button_icons`: which button icons the game shows. |
| `TLG_COLOR_ADJUST` | 0/1 (1) | player | Overrides tlg.ini `color_adjust`: apply brightness/contrast/saturation/gamma to the final SDR picture (not HDR). |
| `TLG_CONFIG` | file path (`tlg.ini` in the working folder) | player | Which settings file to load and save. Launcher sets it to the user folder's tlg.ini. |
| `TLG_CREDITS_FPS` | `30` \| `60` \| `unlocked` (default: no lock) | test | Frame rate of the end credits, unlocked unless this is set. |
| `TLG_DIRECT_MEMORY_ACCESS` | `1`/`y`/`t` = on, else off (off) | debug | Shaders read constants straight from game memory; uses a separate shader cache folder ("-dma"); slower. Launcher Advanced. |
| `TLG_DLAA` | 0/1 (1) | debug | Overrides tlg.ini `dlaa` (anti-aliasing on). Normally derived from the upscaler choice, so setting it can disagree with TLG_UPSCALER. |
| `TLG_DLSS_PRESET` | number 0..15 (0 = driver default; 1..15 = presets A..O) | player | Overrides tlg.ini `dlss_preset`: which DLSS model preset to use. |
| `TLG_DUMP_SHADERS` | `1`/`y`/`t` = on, else off (off) | debug | Emulator setting: write game shaders to disk. |
| `TLG_ENGINE_FPS` | `30`, `60`, `120`, `240`, `1000`; other = 120 (tlg.ini `engine_fps`, default 120) | player | Game engine update rate for this launch; also the present limit. Launcher always sets it (30/60/120/1000). |
| `TLG_ENGINE_PRESET` | `auto` \| `dedicated` \| `integrated` (default `auto`: by the graphics card in use) | player | Overrides tlg.ini `engine_preset` (launcher and menu "Engine mode"): the engine's own settings for a card of its own or for graphics inside the processor, from the next start. Not what the picture looks like. Integrated: the scans of the depth passes one after another, the physics question on the shared queue, no thread that stays awake for it, the game's workers sleep while blocked, no lanes with `TLG_CARD_LANES=1`. A switch set by hand wins over the preset. In force: `/engine_preset` and a line in the log. |
| `TLG_FAST_LOADING` | `1` = on (default off) | player | The loading screen after Continue ends as soon as everything is loaded; its picture and fades run four times as fast for that. Off = the game's own times (10 to 13 seconds at least, however fast the disk is). |
| `TLG_FEATHER_COUNT` | `100`, `50`, `33` (100) | player | Overrides tlg.ini `feather_count` (menu "Feathers"): all of the fur, every second or every third is drawn, for the camera and the lamps. Arico Engine only, live. |
| `TLG_FG` | 0 off, 1 DLSS FG, 2 FSR 3.1 FG; other = 0 (0) | player | Overrides tlg.ini `frame_generation`: frame generation type; blocked at 30 FPS or below. |
| `TLG_FOG_DETAIL` | `100`, `50` (100) | player | Overrides tlg.ini `fog_detail`: the fog's cells across the picture, 128 x 72 or half of both. Arico Engine only, from the next start. |
| `TLG_FPS_LIMIT` | number; -1 = none, 0 = no limit, >0 = cap (-1) | test | Fixed present frame cap; when set at all, the menu FPS limit no longer changes it live. |
| `TLG_FRAMES_AHEAD` | 1, 2 or 0 (= unbounded); other = 1 (1) | player | Overrides tlg.ini `frames_queued`: how many frames the GPU thread may run ahead of the GPU (menu "Frames queued"). |
| `TLG_FRAME_STATS` | driver: `1`/`y`/`t` = on; GPU thread/draw prep: any value (even 0) = on (off) | test | Prints flip rate and frame time spread every 5 s plus GPU-thread stats. Launcher default env sets 1. |
| `TLG_FSR_SHARPNESS` | number 0..4 (1.75 = 175%) | player | Overrides tlg.ini `sharpness`: sharpening strength (AA step's RCAS, or CAS on the final picture capped at 100%). |
| `TLG_FULLSCREEN` | `1` = on, else off (off) | player | Older launchers: asks for borderless fullscreen when the saved display mode is windowed. |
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
| `TLG_LAB` | file path (unset = off) | debug | File of Lab tab tuning rows, re-read while running. |
| `TLG_LANG_FONT` | font file path (unset = built-in) | player | Font file used for a language pack (face 0). |
| `TLG_LANG_PACK` | path of a language JSON (unset = English) | player | Language pack to load. Launcher sets it. |
| `TLG_LEAF_AO` | `off` or `strength 0..1[,radius m 0.1..10[,material 0..31...]]` (tlg.ini `leaf_ao`; material 14) | test | Overrides tree-crown shade darkening; `off` leaves the shader pass out. Parsed once. |
| `TLG_LEVEL_SELECT` | 0/1 (0) | player | Overrides tlg.ini `level_select`: unlock the game's level select and QA menu. |
| `TLG_LUA_DUMP` | folder path (unset = off) | debug | Writes every Lua chunk the game loads into this folder. |
| `TLG_LUA_EXEC` | file path (unset = off) | test | Runs the Lua file once each time it changes (live console). Used by scene check. |
| `TLG_MOD_FOXTAIL` | 0/1 (0) | player | Overrides tlg.ini mod key: brings back the cut foxtail toy (Trico Tricks buttons). |
| `TLG_MOD_HINTS` | 0/1 (0) | player | Overrides tlg.ini mod key: plays 23 cut narrator hints. |
| `TLG_MOD_HORNS` | 0/1 (0) | player | Overrides tlg.ini mod key: the boy wears ICO horns. |
| `TLG_MOD_MISCHIEF` | 0/1 (0) | player | Overrides tlg.ini mod key: makes the cut trophy "Mischief" winnable. |
| `TLG_MOD_PLAYS` | 0/1 (1) | player | Overrides tlg.ini mod key: sealed act where Trico sniffs and paws the boy. |
| `TLG_MOD_THROW_UP` | 1 = on, else 0 (0) | player | Overrides tlg.ini mod key: Trico throws up after eating many barrels. |
| `TLG_MOD_TREASURES` | 0/1 (0) | player | Overrides tlg.ini mod key: own every treasure (written to the save). |
| `TLG_MOUSE` | 0/1 (1) | player | Overrides tlg.ini `mouse_enabled`: the mouse turns the camera. |
| `TLG_MOUSE_INVERT_Y` | 0/1 (0) | player | Overrides tlg.ini mouse invert Y. |
| `TLG_MOUSE_SENS` | number 0.05..10 (3.0) | player | Overrides tlg.ini `mouse_sensitivity` (menu allows 0.1..5). |
| `TLG_NO_TRICO_CAM` | any value = on (off) | test | Grip test: every 0.5 s switches off Trico's attention camera zones so the camera stays put. |
| `TLG_PICKS` | bits, sum of `1`, `2`, `4`, `8`; `0` = off (default 15 = all) | debug | Four small savings: 1 a hook's setting is read from the environment once; 2 the wetness force step is left out when no force can act; 4 engine buffers are found in a flat list; 8 a read-back is handed out without a second copy (only to the thread that made it, with the row widths and alignment of the texture's own memory). `16` added = check mode for tests: every buffer search is done both ways, the judged force list is compared with what the GPU gets, the readers are listed. Live: `/test_delay?picks=BITS`, counts: `/picks`. |
| `TLG_RENDER_RES` | `WxH`, non-empty = on (off) | debug | Older start-up-patched game resolution path; no FSR 4/TAA native. Compatibility only. |
| `TLG_RENDER_RESOLUTION` | `WxH` (= output size) | player | Render size below the output; the engine upscales it with DLSS/FSR/game pass. Launcher sets it from the Quality choice. |
| `TLG_RESOLUTION_PATCH` | `WxH`; bad value = 1920x1080 (unset = off) | player | Output/game frame size; forces Native AA preset. Launcher sets it when the resolution patch is applied. |
| `TLG_SETTINGS_RELOAD` | file path (unset = off) | test | When this file appears (checked each frame) it is deleted and tlg.ini is read again. |
| `TLG_SHADER_PREBUILD` | 0/1 (1) | player | Overrides tlg.ini `shader_prebuild`: build the shipped shader list into the cache in the background at start. |
| `TLG_SHADOW_LITE` | number 0..400, meant 0/1 (0) | player | Overrides tlg.ini `shadow_lite`: 1 leaves out the closest of four sun shadow layers. |
| `TLG_SHADOW_STAGGER` | `0` \| `1` (tlg.ini `shadow_stagger`, default 0) | player | Overrides tlg.ini `shadow_stagger` (menu "Shadow timing"): redraws the far sun shadow maps less often (nearest every frame, next every 2nd, far ones every 3rd). The Steam Deck entries turn it on. |
| `TLG_SHOW_FPS` | 0/1 (0) | player | Overrides tlg.ini `show_fps`: performance overlay (F10 toggles). |
| `TLG_SLOW_MOTION` | 0 = cap at 30 FPS, 1 = skip (tlg.ini `slow_motion`, default 0) | test | How slow-motion scenes are handled; wins over the tlg.ini value. |
| `TLG_SMAA` | 0/1 (0) | player | Overrides tlg.ini `smaa`: SMAA 1x on the final picture, HUD included. |
| `TLG_START_POINT` | `<stage>:<area>` (unset = normal start) | test | Warps to this point a second after the title screen. Launcher "Start at..." and benchmark set it. |
| `TLG_TEXPACK_DIR` | folder path (`texpack`) | player | Root folder of the texture pack. Launcher sets it. |
| `TLG_TRICOPILOT` | `1` = on (off) | test | Self-driving Trico for the whole run (benchmark). |
| `TLG_TRICOPILOT_CAM` | `near` \| `middle` \| `far` \| `game` (middle) | test | Camera that watches Trico while Tricopilot drives (benchmark tab). Picture only, not the numbers. |
| `TLG_TRICO_DROOL` | 0 off, 1 always, 2 as planned; other = 0 (0) | player | Overrides tlg.ini `trico_drool`: Trico drools (2 = when he wants the smell pot/bottle). |
| `TLG_TRICO_HELMET` | 0..4; other = 0 (0) | player | Overrides tlg.ini `trico_helmet`: 0 story, 1 armour helmet, 2 broken, 3 other Trico's mask, 4 none. |
| `TLG_BOY_LOOK` | 0..11; other = 0 (0) | player | Overrides tlg.ini `boy_look`: 0 the boy, 1..10 village children A..J, 11 the tattoo boy (the game's own cutscene models). |
| `TLG_BOY_TATTOOS` | 0..4; other = 0 (0) | player | Overrides tlg.ini `boy_tattoos`: 0 as in the story, 1 none, 2 full, 3 full and glowing, 4 faded. The game's own tattoo level and glow on the boy's skin material only; the save keeps its own level. |
| `TLG_TRIMS` | bits, sum of `1`, `2`, `4`, `8`, `16`, `32`, `64`, `256`, `512`, `1024`, `2048`; `0` = off (default 383 = all but 512, 1024 and 2048) | debug | Small wastes taken out: 1 the statistics of the draw path are counted by each thread for itself; 2 a thread that finds an engine lock taken pauses and yields before it sleeps; 4 the window is cleared only when the picture leaves bars; 8 the scans of the depth passes on the render thread and the pass workers run side by side; 16 a draw is recorded without the lock of the pipeline table (8 and 16 only gain together; 8 is off by default with a graphics unit inside the processor, where it costs 2 %); 32 a compute job's flat user data holds only the words its shader reads, straight from the engine's objects; 64 a particle job's record count is kept when it is written, no sampler setting for a job without samplers. 256 the C library's sort swaps 8 bytes a round instead of one (`/sort_check` compares). `128` added = check for tests: the words of 32 and 64 are also made the old way and compared (stats `vkb.compute.flat_direct`, `particle_batch`). Live: `/test_delay?trims=BITS`, counts: `/trims`. 512 (not in the default) a compute job's buffer view or buffer UAV that answered before is taken again while every word behind the answer is the same (stats `vkb.compute.remembered`). `128` added = check for tests: the words of 32 and 64 are also made the old way and compared (stats `vkb.compute.flat_direct`, `particle_batch`, `remembered`), and compute jobs that follow each other with no other stream job between them are counted (`vkb.compute.runs`). Live: `/test_delay?trims=BITS`, counts: `/trims`. 1024 memory the drawing thread needs next is fetched ahead, and passes handed to workers copy only what a draw reads. 2048 the render scene's constant buffers are written by our own code. 4096 (off) constant buffers written by our code on whole lines, with no locked instruction after the copy. 8192 (off) a compute job's shader variant is taken again while the same shader has the same objects (`128` compares). |
| `TLG_TRUST_METER` | 0..2 (0) | player | Overrides tlg.ini trust meter: Trico's trust level 1-16 bottom left (1 always, 2 only in pause menu). |
| `TLG_UPSCALER` | `off` \| `fsr3` \| `fsr4` \| `taa` \| `dlss` \| `xess`; other = off (tlg.ini `upscaler`) | player | Which AA/upscaler to use. An old tlg.ini with `fsr411` gets FSR 4. |
| `TLG_UPSCALE_PRESET` | 0..6; 5/6 load as 0 (tlg.ini `preset`) | player | Overrides tlg.ini `preset`: 0 Native AA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance. Launcher also reads it for render size. |
| `TLG_VBLANK_HZ` | number; <=0 = 480 Hz and display-refresh limit (60) | debug | Emulator setting: simulated vblank rate. Launcher sets 240 (1000 when unlocked). |
| `TLG_VK_MARKERS` | `1`/`y`/`t` = on, else off (off) | debug | Adds game and host debug markers to Vulkan commands. |
| `TLG_VK_VALIDATION` | `1`/`y`/`t` = on, else off (off) | debug | Vulkan validation layer (needs Vulkan SDK). Launcher Debug Flags tab. |
| `TLG_VK_VALIDATION_SYNC` | `1`/`y`/`t` = on, else off (off) | debug | Vulkan validation of synchronization. |
| `TLG_WINDOW_ICON` | BMP file path (unset = no icon) | player | Window icon; launcher converts the game's icon0.png to BMP and sets it. |
| `TLG_LUA_INJECT` | Lua file path (default unset = off) | test | Runs that Lua file once when the first matching scene is entered, so a headless run can drive a scripted event. |
| `TLG_LUA_INJECT_SCENE` | text in a scene name (default unset = any scene) | test | With TLG_LUA_INJECT: the file runs at the first scene whose name contains this text. |
| `TLG_TEST_GC_SCALE` | factor, decimal (default 1.0) | test | Scales the Lua garbage collector's per-frame time budget, to test its effect; heap size is reported to check it stays flat. |
| `TLG_UI_CANVAS` | `WxH` (default unset; the launcher sets it) | player | The UI canvas size the launcher applied. When the canvas is taller than 1080, subtitles move down by (H-1080)/2. |
| `TLG_VKB_PIPELINE_CACHE_FILE` | `0` = off (default on) | debug | Keeps the driver's pipeline cache on disk in the user's cache folder; `0` makes every pipeline from nothing at each start. |
| `TLG_ANISO` | 0, 2, 4, 8 or 16 (0 = the game's own filter) | player | Overrides tlg.ini `aniso`: texture anisotropy. |
| `TLG_BRIDGE_CATCH_REACH` | metres, above 1.1 and below 10 (unset = the game's 1.1) | test | Widens the distance in the bridge scene's Lua at which Trico catches the boy. |
| `TLG_SHADOW_SCALE` | 0, 1 or 2 (1) | player | Overrides tlg.ini `shadow_scale`: shadow map size 2048 times this value; 0 = 1024 (half). |
| `TLG_LEGACY_LOWEND_SHADOW` | `1` = old; unset/other = new (default new) | test | The Low-end PC preset (and the Steam Deck entry built on it) sets Shadow resolution 1024 (`shadow_scale=0`, issue 373); `1` keeps the game's 2048 in that preset (launcher and in-game menu alike). |

## GPU memory: buffers, textures, readbacks

GPU memory pools and budget.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_BLOCK1D` | `1` = on (default off) | player | Creates block-compressed 1D textures as 2D images of height 1, for drivers that refuse BC 1D images. Launcher Advanced dialog. |
| `TLG_A18_CENSUS` | value starting with `1` = on (default off) | debug | Counts every engine GPU allocation (garlic and onion) by the code that asked for it, keeping live bytes until the free. |
| `TLG_A18_L7_SKIP` | comma list of hex caller addresses (default none) | debug | At A18 level 7, allocations from these callers stay in the PS4 heaps instead of arena memory, for bisecting. |
| `TLG_DEFER_FREE` | frames K (default 0 = off) | debug | Holds the engine's garlic and onion heap frees for K game frames. |
| `TLG_DEFER_HEAP` | `garlic` \| `onion` \| `other` (default all) | debug | With `TLG_DEFER_FREE`, holds only the frees of this heap. |
| `TLG_DELETE_DELAY` | frames N (default 0) | debug | Adds N frames to the game's own delay before a deleted object is freed. |
| `TLG_FREE_HOLD_FRAMES` | N frames, `0` = no frame rule (default 3) | debug | Also keeps freed blocks for N engine frames. |
| `TLG_HOLD_TRACE` | `1` = on (default off) | debug | Writes a line to `user/log/free_hold.csv` every 250 ms. |
| `TLG_RAYCAST_SHADOW` | value starting with `1` = on (default off) | debug | Runs a CPU port of the ray-against-triangle shader next to the GPU one and compares the results (readback elimination step 1); counters on /raycast. |
| `TLG_TSHARP_WATCH` | value starting with `1` = on (default off) | debug | Sets a hardware write watch on the texture descriptor that a 1920x1088 texture view keeps, to find the code that changes it. |
| `TLG_VKB_A18_GNF_STAGING` | value starting with `1` = on (default off) | test | Passes a texture file the engine loads (GNF) on whole, so a texture can take its data from that file. |
| `TLG_VKB_A18_NO_GUEST` | level `0`-`9` (default 7) | test | Moves the engine's GPU allocations into the new engine's own memory: 1 = 2D file textures, 2 = also arrays and cubes, 3 = 3D, 4 = render and depth targets, 5 = empty fixed buffers, 6 = everything else, 7 = every allocation. At 7 or more, the game's memory pool shrinks by 3808 MB (minimum 2560 MB). |
| `TLG_VKB_CHANGED_MIN` | bytes (default 1048576 = 1 MiB) | test | Smallest buffer size that gets changed-page copies. |
| `TLG_VKB_HOST_CACHE` | value starting with `1` = on (default off) | test | Kill experiment: a 2 GiB GPU area caches in-place buffers at first use, so data goes stale. |
| `TLG_VKB_HOST_SCRATCH` | value starting with `1` = on (default off) | test | Kill experiment: a 256 MiB zeroed buffer stands in for in-place buffers. The picture is wrong. |
| `TLG_VKB_NO_HEAP_MOVER` | value starting with `1` = on (default off) | test | The PS4 heap mover never moves textures, so material setup never waits on it. |
| `TLG_VKB_RB_VERIFY` | list of codes: `sr` (staging readback reader), `fur` (fur results) (default empty = off) | debug | For each named readback, our code runs after the engine's into a dry sink and the results are compared. |
| `TLG_VKB_RING_PLACED` | `0` = off (default on; Linux only, needs VK_EXT_map_memory_placed) | debug | Maps the frame ring's GPU memory at an address below 40 bits that we choose; `0` = the driver's own address. |
| `TLG_VKB_TEST_TICK_COPY_MB` | MB, 0 = off (default 0) | test | Copies that many MB inside a device buffer once a tick, to measure what a per-tick copy would cost (nothing reads it). |
| `TLG_VKB_TEXTURE_PACK` | `0` = off (default on) | debug | The new engine swaps in texture pack pictures; `0` = no swap and the menu row is greyed. |
| `TLG_VKB_WRITE_WINDOWS` | value starting with `1` = on (default off) | test | A written buffer binding with a proven write window is tracked by that range only, not the whole binding. |

## Renderer

Vulkan renderer, upscalers, presentation and GPU tools.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_CARD` | DRM card name such as `card1` (default: the first card with GTT memory counters) | test | Which card the memory sampler `tools/vkb-sweep/memsample.sh` reads. |
| `TLG_CARD_LANES` | `1` = on while the card is the limit (a picture is finished on the card about one picture time after it was handed over), `3` = always on, `2` = the queues are there, switched live with `/test_delay?card_lanes=0`, `1` or `auto` `0` = none (default `1`; it leaves them out with the integrated engine preset, where they cost 1 to 3 %) | test | Three lanes on the card: the drawing on the graphics queue, what prepares the next picture (skinning, normals, water, leaves, plants, wetness) and particles with fog each on a compute queue beside it. A lane waits for another only where they use the same memory. `/card_lanes` tells what went where; `/test_delay?lanes_check=1` checks for missing waits (slow). |
| `TLG_CARD_LANES_CHECK` | `1` = on (default off) | debug | Checks every pair of jobs on different queues of the card for a missing wait (slow). Live: `/test_delay?lanes_check=1`; counted in `/stats` under `card_lanes.check`. |
| `TLG_DLSS` | `0` = off; unset/other = on (needs the DLSS DLLs) | debug | 0 never loads the DLSS bridge, so DLSS/DLAA/DLSS FG are reported unavailable. |
| `TLG_DLSS_NGX_LOG` | `1` = on, `2` = verbose; unset/other = off | debug | NVIDIA's own DLSS log into the port's log, for checking the integration. |
| `TLG_FRAME_STATS_MS` | milliseconds, >0 (default 5000) | test | Window of the TLG_FRAME_STATS FPS/frame-time log line; bench and scene-check set 1000 for per-second FPS. |
| `TLG_FSR4_DIR` | folder path (default `fsr4_shaders`, relative to the working folder) | player | Folder with the FSR 4 model shaders and weights; the launcher sets it to its own `fsr4_shaders` folder when present. |
| `TLG_FSR4_OPT` | `0` = off; unset/other = on (default on) | test | Loads FSR 4 passes from the `opt/` subfolder (made by tools/fsr4_optimize.sh) when present; 0 always uses the original passes. |
| `TLG_FSR4_PROFILE` | `1` = on; unset/other = off | debug | Creates a timestamp query pool and logs GPU time per FSR 4 pass. |
| `TLG_PHOTO_WHITE_NITS` | number >= 50 (default 203) | player | HDR brightness in nits that maps to near-white in the normal (SDR) photo-mode PNG. |
| `TLG_PRESENT_THREAD` | `0` = off; unset/other = on (default on) | test | Runs presenting on a separate swap thread; 0 presents on the screen thread itself. |
| `TLG_SHADER_BUILD_STATS` | `1` = on; unset/other = off (stats also on with shader_prebuild). Arico Engine: on unless `0` (a line per shader built while playing and the 5-second summary); `1` adds the per-frame and cache-use lines | test | Logs a line per shader the game had to translate itself and per cache lookup, to grow and check the shader list. |
| `TLG_TEXPACK_BUDGET_MB` | number of MB, 0/unset = driver budget | test | The texture pack acts as if the GPU memory budget were this size, to see what a smaller card would do. |
| `TLG_TEXPACK_LOG` | any value = on (even `0`); unset = off | debug | Logs every texture-pack texture loaded and each missed texture (256 px wide or more) once. |
| `TLG_TEXPACK_TINT` | any value = on (even `0`); unset = off | debug | Swaps red and blue of pack colour textures so replaced textures are visible on screen. |
| `TLG_VKB_PAR_SUN` | `0` = off (default on) | speed | The sun's two near shadow maps are drawn by a pass worker, as the spot lights' shadows already are. Counts outdoors, where they are up to half of all draws. Live: `/test_delay?par_sun=`. |
| `TLG_VKB_RELEASE_AT_SUBMIT` | `1`, `2` (default) | debug | When the work of a game queue goes to the GPU. `1` = only after the game's submit of that queue, with the game's waits between its queues kept (the default before call order). `2` = in the order the game made it; only the physics' queue waits for its submit, and the copy inside the engine's Map is made once its caller has filled the block. Live: `/test_delay?release=1` or `2`. |
| `TLG_XESS` | `0` = off; unset/other = on (needs libxess.dll, Windows) | debug | 0 never loads XeSS, so it is reported unavailable. |
| `TLG_CAPTURE_TEST` | seconds N (default 0 = off) | test | Self test: takes a screenshot and a video N seconds after the first frame. |
| `TLG_CAPTURE_TEST_SECONDS` | seconds (default 5) | test | Length of the capture self-test video. |
| `TLG_CONST_OFFSET_FLOATRULE` | `0` = off (default on) | debug | Under the constant-offset layout every load element size gets its own offset; `0` keeps the old rule. Part of the shader cache's translator key. |
| `TLG_COUNTER_RING` | any value except empty or `0` = on (default off) | debug | Samples counters at every present into `user/log/counter_ring.csv` (marks in `counter_ring_marks.txt`). |
| `TLG_COUNTER_SNAPSHOT` | `0` = off (default on) | debug | Every 20 s the game writes its counters to `user/log/last_counters.json` and a line to `user/log/stats_history.jsonl`; the first time a rare event comes up also to `user/log/rare_<kind>_counters.json`. Works without `TLG_DEBUG_SERVER_PORT`. |
| `TLG_DARK_FRAMES` | `1` = on (default off) | debug | Dark-frame monitor: shrinks each frame to 256x144 and logs any frame clearly darker than both neighbours. |
| `TLG_DEBUG_SERVER_PORT` | port, `0` = off (default off, also from the launcher; the sweep sets 8790, `tools/dev/play_start.ps1` 7777) | debug | Port of the local debug server on 127.0.0.1 (`/status`, `/stats` and more). The counter files (`TLG_COUNTER_SNAPSHOT`) and the crash files in `user/log` are written without it too. To switch it on by hand, set it before starting the launcher or the game. |
| `TLG_DECAL_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the decal pass loop instead of the engine's. |
| `TLG_DEV_KEYS` | value starting with `1` = on (default off) | debug | Under the new engine the keys F5 to F9, F12 and Print Screen run the dev tools (frame walk, glitch marker, profilers, screenshot and video) instead of the player's F8, F9, F12 and Print Screen. |
| `TLG_EXTRA_FRAMES` | N (default 0) | test | Decoupling prototype: renders and presents up to N extra frames of the last game tick while no new frame is posted. Also set via `/test_delay`. |
| `TLG_EXTRA_FRAMES_OBJECTS` | `0`, `1`, `2` (default 0) | test | `1` rebuilds the objects' constant blocks from the extra frame's camera; `2` also moves each model matrix forward. |
| `TLG_EXTRA_FRAMES_S10` | `1` = on (default off) | test | The extra frames also run the S10 particle step. |
| `TLG_EXTRA_FRAMES_STILL` | `0`, `1`, `2` (default 0) | test | `1` makes the extra frames repeat the tick's camera (no extrapolation); `2` restores the view right after capture (the old order). |
| `TLG_FIF_GAME_WAIT` | `0` off, `1` until the frame's end-of-pipe interrupt, `2` until the raster thread ran the frame (default: on at frames-in-flight 0, else off) | test | The game thread waits for its own frame. |
| `TLG_FIF_PRESENTER_WAIT` | `0` \| `1` (default: on at frames-in-flight 0, else off) | test | The presenter waits for the frame it just made. |
| `TLG_FLIGHT` | `0` = off (default on) | debug | Per-thread flight recorder, read by `/flight`, the crash report and the glitch marker. |
| `TLG_FORWARD_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the forward pass loop instead of the engine's. |
| `TLG_FRAMES_IN_FLIGHT` | `0` = the game waits for its own frame, `1` = one frame in flight (default 0 or the frames.json value; the launcher sets 1) | player | Overrides `user/custom_configs/<serial>.frames.json`. |
| `TLG_FRAMEWALK` | `0` = off (default on) | debug | F5 freezes the frame and enables the recording keys (Shift+F5 = debugger mode). The keys need `TLG_DEV_KEYS`. |
| `TLG_FRAMEWALK_CAPTURE` | `0` = off (default on) | debug | In debugger mode, F5 captures one whole frame before freezing; `0` freezes at once. |
| `TLG_GBUFFER_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the G-buffer pass loop instead of the engine's. |
| `TLG_GEN_NATIVE_LEAF` | level number (default 0) | debug | ≥2 native forward prologue, ≥4 native per-primitive resource set, 5 also instance-group bind and special token. |
| `TLG_GLITCH_AUTO` | `1` = on (default off) | debug | Automatic glitch detector: saves an odd frame and its neighbours as PNG in `user/log/glitch_auto`. |
| `TLG_GLITCH_AUTO_THRESHOLD` | score (default 15) | debug | Score above which the glitch detector saves frames. |
| `TLG_HOOK_PROF` | any value except empty or `0` = on (default off) | debug | Every hook handler runs inside a profiler probe named `hook.<name>`. |
| `TLG_INST_CLAIM` | `0` = off (default on) | debug | The render side claims the instance-refresh mark atomically before the rebuild, so late changes are not lost. |
| `TLG_INST_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the GPU instancing loop instead of the engine's. |
| `TLG_JOB_GEN` | `0` = off (default on) | debug | The scene's small async jobs are issued by our code. |
| `TLG_JOB_MIN_US` | µs (default 8) | debug | Frame-profiler jobs shorter than this are not written. |
| `TLG_MARKER` | value starting with `0` = off (default on) | debug | The glitch marker: F6 (full) or F7 (light) writes a `user/log/glitch_<n>_<time>/` folder with recent draws, counters and the frame; 0 turns the keys and the draw table off. The keys need `TLG_DEV_KEYS`. |
| `TLG_OWNERSHIP_GATE` | unset, empty or starting with `0` = off; any other value = on (default off) | debug | The game's frame slot wait counts frames the raster thread has not reached instead of frames the GPU has not finished; needs frame depth 2. |
| `TLG_PASS_LOOPS_VERIFY` | comma list of pass loop names (default none) | debug | Runs the engine's version of each named pass loop, then ours dry from the same state, and compares the draws and calls. |
| `TLG_PHYSICS_VERIFY` | comma list, e.g. `snoop`, `delay_gather` (default none) | debug | Runs the engine's version of the named physics part and checks ours against it. |
| `TLG_POST_SETUP_TRACE` | value starting with `1` = on (default off) | debug | Logs every render API call inside the SMAA and tile post-effect setups ("setup-trace" lines), to compare the engine's run with ours. |
| `TLG_PROF_GROUPS` | comma list of probe group names (default: every group) | debug | Which probe groups the Shift+F9 profiler capture records (the key needs `TLG_DEV_KEYS`). |
| `TLG_PROF_LEVEL` | 1..9 (default 2) | debug | Probe detail level of the Shift+F9 profiler capture; higher records finer probes. |
| `TLG_PROF_SECONDS` | seconds, 1..60 (default 10) | debug | Length of the Shift+F9 profiler capture. |
| `TLG_PROF_THREADS` | comma list of thread name parts, or `all` (default: the raster thread; with the new renderer its render, present and vkb threads) | debug | Which threads the Shift+F9 profiler capture records. |
| `TLG_PROGRESS_WAITS` | value starting with `0` = off (default on) | debug | The frame gate's wait has no time limit while frame counters still move; it gives up only after 10 s without progress. |
| `TLG_PUBLISH_OBJECT_IDS` | value starting with `1` = on (default off; also /test_delay?publish_ids=1) | test | Fills the object id buffers from ids computed at SceneDraw for that frame, not from the engine object list already rebuilt for the next tick. |
| `TLG_RARE_EVENT_TEST` | set to any value = on, even `0`; a positive number = seconds, else 3 (default off) | debug | Makes up one rare event and open item after that many seconds, to check the rare_events.txt file and the snapshot (not with `TLG_COUNTER_SNAPSHOT=0`). |
| `TLG_RENDERDOC` | value starting with `1` = on (default off) | debug | Loads RenderDoc from TLG_RENDERDOC_DIR before Vulkan starts and enables its layer for this process only, for frame captures (/renderdoc?capture=1). |
| `TLG_RENDERDOC_AT` | present number, or a comma list (default unset) | debug | With TLG_RENDERDOC=1: captures the frame after each listed present. |
| `TLG_RENDERDOC_DIR` | folder path of a portable RenderDoc (default unset) | debug | Where TLG_RENDERDOC=1 loads RenderDoc from; without it RenderDoc is not loaded. |
| `TLG_RENDERDOC_TAG` | name (default `tlg`) | debug | File name prefix of RenderDoc captures: `user/log/rdc/<name>_frameX.rdc`. |
| `TLG_CONSTANT_PLACES` | `0` = off (default on) | test | Each new contents of a constant buffer gets a place of its own behind the frame ring and keeps it until the next contents (arico/device/constant_places.h). Counts: `/stats` group `constant_places`. |
| `TLG_RING_AGE` | `1` = on (default off) | debug | Looks for values in the frame ring that are used longer than their memory is kept: `/stats` group `ring_age` and the log name the programs (arico/diag/ring_age.h). |
| `TLG_SCENE_CULL_VERIFY` | list of part names: init, planes, spawn, volume, skin, cascades (default none) | debug | Runs the engine's version of each named culling helper on a copy and compares it with ours. |
| `TLG_SCENE_DRAW_VERIFY` | list of part names: lights, views (default none) | debug | Runs the engine's version of the named SceneDraw records into a scratch copy and compares them byte by byte with ours. |
| `TLG_SCENE_PREPARE_VERIFY` | comma list: geometry, gather (default none) | debug | Checks our overlay geometry or scene gather against the engine's. |
| `TLG_SITE_CENSUS` | `1` = on (default off) | debug | Counts the draws by the call site that made them (engine code or a generator, native or not); published in the draw site census. |
| `TLG_SITE_GEN` | value starting with `0` = off; any other value = on (default on) | debug | The dispatch site generators: our code does the engine's steady-state loop tails and dispatches instead of the engine's code. |
| `TLG_SKIN_GEN` | value starting with `0` = off; any other value = on (default on, unless the engine scene loops are given back) | debug | Our generator runs the skinning loop instead of the engine's code. |
| `TLG_TEST_DELAY_GPU_US` | microseconds (default 0 = off) | test | Sensitivity test: adds a serial GPU spin of that length once a frame (its rate measured by timestamps on the machine, at most 1 s a frame; /test_delay shows the real length under gpu_spin), to see if the GPU is on the critical path; changeable live via /test_delay. |
| `TLG_TEST_DELAY_PRESENT_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long on the presenter thread before each present; changeable live via /test_delay. |
| `TLG_TEST_DELAY_RECORD_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long once a frame on the recording thread of the frame's first graphics submit. |
| `TLG_TEST_DELAY_RENDER_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long once a frame on the engine's render thread (at the flip). |
| `TLG_TEST_DELAY_RESOLVER_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long once a frame on the resolver thread (vkb:Recorder). |
| `TLG_TEST_DELAY_TASK` | `<name>@<us>[+<name>@<us>...]` (default unset) | test | Sensitivity test: busy-waits that long at the end of each run of the named engine task (needs a spans file). |
| `TLG_UI_TRACE` | value starting with `1` = on from the start (default off) | debug | Traces what the chosen UI pixel shaders read from game memory. It can also be started in-game with /uitrace. It writes uitrace.json. |
| `TLG_UI_TRACE_PS` | comma list of hex pixel shader hashes (default `bb4d66bf`) | debug | Picks which pixel shaders the UI trace follows. |
| `TLG_SHADOW_RATE` | `a,b,c,d` redraw rates per sun shadow layer, nearest first (unset = 1,2,3,3 when shadow timing is on) | test | Arico Engine only: sets other shadow timing rates and turns shadow timing on by itself; 1 = every frame. |
| `TLG_VKB_AA` | `fsr3` (or `1`), `fsr4`, `dlaa`, `taa`, `xess`, `auto`, `off` (or `0`) (default off; the launcher sets it) | player | Anti-aliasing at start. `auto` = DLAA if DLSS is installed, else FSR 4 on RDNA 4, else FSR 3.1. A choice that cannot run hands over to another one. |
| `TLG_VKB_AA_CENSUS` | value starting with `1` = on (default off) | debug | Counts draws per depth target (writes and tests) for the anti-aliasing work. |
| `TLG_VKB_AA_CHOICE` | `0` = old way (default on) | test | Read by the launcher and the engine. With 0, `taa` or unknown values mean AA off without a log line, and the launcher only passes dlss, fsr3 and fsr4. |
| `TLG_VKB_AA_JITTER` | `0` = off (default on) | debug | The camera jitter that anti-aliasing needs. |
| `TLG_VKB_AA_LIVE` | `0` = off (default on) | test | Lets the in-game Anti-aliasing row switch AA live. With 0, the row is greyed and DLSS only starts for `TLG_VKB_AA=dlaa`. |
| `TLG_VKB_AA_MESH_KEY` | `0` = old key (default on) | debug | Matches a jittered draw with its pre-pass by the mesh. The old key never matched. |
| `TLG_VKB_AA_OTHER_OFF` | value starting with `1` = on (default off) | test | A menu choice the engine has no AA for runs without AA instead of handing over to FSR 3.1. |
| `TLG_VKB_AA_PASS_FRAME` | `0` = old way (default on) | debug | Pass workers use a copy of the frame's jitter state. With 0 they share live state, which caused a crash. |
| `TLG_VKB_AA_SHARPNESS` | number `0`-`1` (default 0.5) | test | AA sharpness. Only used when the player's Sharpening setting does not apply; otherwise it is ignored with a log note. |
| `TLG_VKB_AI_CONTROLLER_VERIFY` | value starting with `1` = on (default off) | debug | Works out the AI controller step on a copy, runs the engine's version, and compares the two. |
| `TLG_VKB_AI_PREPARE_VERIFY` | value starting with `1` = on (default off) | debug | The engine runs the AI prepare step, and hooks compare our decisions on the same state. |
| `TLG_VKB_ALL_STATE` | value starting with `1` = on (default off) | debug | Sends all draw state on every draw instead of only what changed. |
| `TLG_VKB_ANIM_VERIFY` | text holding part names such as `prop`, `sort` (default none) | debug | Checks our animation player against the engine's in the same run. |
| `TLG_VKB_ASYNC_CENSUS` | value starting with `1` = on (default off) | debug | Logs async compute work next to graphics work, in recording order. |
| `TLG_VKB_ASYNC_CENSUS_FROM` | frame number (default 1600) | debug | The frame from which the async census logs 3 frames to log/vkb_async_census.txt. |
| `TLG_VKB_BARRIER_BY_SHADER` | value starting with `1` = on (default off) | debug | Per compute shader: commands checked, barriers made, and the first cause. |
| `TLG_VKB_BATCH_MAX` | number of draws (default 128; `0` = cut only at the pass end) | test | Ends a draw batch after this many draws, so recording starts sooner. |
| `TLG_VKB_BR_VERIFY` | text containing `b3` = on (default off) | debug | Checks our begin-recording bounding box dispatch list against the engine's. |
| `TLG_VKB_CAMERA_VERIFY` | comma list of `manager`, `after`, `physics`, `bridge`, `sensors`, or `all` (default off) | debug | Compares our camera tasks with the engine's. |
| `TLG_VKB_CAS` | `0` = off (default on) | test | CAS sharpening on the finished picture, from the menu's Sharpening rows. With 0 there is no CAS and the rows are greyed. |
| `TLG_VKB_COMPUTE_DELAY_US` | microseconds (default 0) | test | Busy-waits before a compute submit's records run, to test whether they hold up the frame. |
| `TLG_VKB_CONTRACT` | value starting with `1` = on (default off) | test | Lets the driver fuse multiply-add in pixel and compute shaders. Changes the shader store's translator settings. |
| `TLG_VKB_DEAD_VIEW_CHECK` | value starting with `1` = on (default off) | debug | Race hunt: logs views destroyed soon after they were bound, with instance group traces. |
| `TLG_VKB_DESTROY_DELAY` | graphics submits `3`-`600` (default 3) | debug | How long our objects stay alive after the engine deletes them. |
| `TLG_VKB_DEV_LOG` | value starting with `1` = on (default off) | debug | Writes the developer dumps at info level. |
| `TLG_VKB_DLAA_FALLBACK` | `0` = old way (default on) | test | DLAA that cannot run hands over to FSR 4 or FSR 3.1. With 0, it is FSR 3.1 without DLSS and no AA if DLSS fails. |
| `TLG_VKB_DUMP_SPV` | comma list of hex shader hashes (default none) | debug | Writes those shaders' compiled files to log/vkb_spv/. |
| `TLG_VKB_EARLY_COMPUTE_FENCE` | value starting with `1` = on (default off) | test | Kill experiment: runs a compute submit's records at once without waiting for the GPU. |
| `TLG_VKB_EVENT_VERIFY` | value starting with `1` = on (default off) | debug | Checks our three event tasks against the engine's. |
| `TLG_VKB_FG` | `dlss`, `fsr`, anything else = off (default unset = follows the in-game row) | test | Fixes frame generation for the session and greys the in-game row. The benchmark sets it to 0. |
| `TLG_VKB_FG_LIVE` | `0` = old rule (default on) | test | Read by the launcher and the engine. The in-game Frame generation row switches live. With 0, the launcher passes `TLG_VKB_FG` instead. |
| `TLG_VKB_FRAME_VERIFY` | text containing `jobs` = on (default off) | debug | Runs the engine's frame job calls and compares their results with ours. |
| `TLG_VKB_FSR4` | `0` = off (default on) | test | FSR 4 anti-aliasing. With 0, fsr4 runs as FSR 3.1, auto picks DLAA, and the FSR 4 device features are not asked for. |
| `TLG_VKB_FULL_BARRIERS` | value starting with `1` = on (default off) | debug | Every barrier waits for all earlier GPU work. |
| `TLG_VKB_HAZARD_LOG` | value starting with `1` = on (default off) | debug | Logs why barriers 150,000 to 150,400 were made, to log/vkb_hazards.txt. |
| `TLG_VKB_HDR_TEST` | `1`/`true` = on (default off) | test | Offers HDR10 to the game when the screen has no HDR10 mode; the screen stays SDR. Also needs HDR to be allowed. |
| `TLG_VKB_HOIST_UPLOADS` | value starting with `1` = on (default off) | test | Moves CPU data copies earlier when the command buffer has not touched the target yet. |
| `TLG_VKB_LAG` | value starting with `1` = on (default off) | test | Kill experiment: a submit waits only for the previous graphics frame, and fences run a frame early. |
| `TLG_VKB_LAP_FENCE` | number of submits (default 0 = off) | test | The engine thread waits until the GPU has finished the graphics submit that many submits back, so a frame cannot draw with the next frame's constants. |
| `TLG_VKB_MATERIAL_VERIFY` | value starting with `1` = on (default off) | debug | Runs our material scroll math on a copy, runs the engine's version for real, and compares the fields. |
| `TLG_VKB_NO_ASYNC_DISPATCH` | value starting with `1` = on (default off) | test | Kill experiment: skips all async compute dispatches. The picture is wrong. |
| `TLG_VKB_NO_RECORD` | value starting with `1` = on (default off) | test | Kill experiment: compute shaders are only compiled, never recorded. |
| `TLG_VKB_NO_STAMPS` | value starting with `1` = on (default off) | test | Kill experiment: no GPU timestamps. |
| `TLG_VKB_OVERLAP` | `0` = off (default on) | test | A submit does not wait for its GPU work; a completion thread runs its records in order. With 0, every submit waits and the recording thread is off too. |
| `TLG_VKB_OVERLAP_CENSUS` | value starting with `1` = on (default off) | debug | Measures how much GPU work overlaps per batch. Run it with `TLG_VKB_RECORDERS=1`. |
| `TLG_VKB_PAR_COPYBACK` | value starting with `1` = on (default off) | debug | With `TLG_VKB_PAR_INLINE=1`: copies the worker's saved context words back over the engine's context after the inline pass, to test whether the end state is the difference. |
| `TLG_VKB_PAR_GBUFFER` | value starting with `1` = on, anything else = off (default: on) | debug | Draws the G-buffer passes on the parallel pass workers; `0` gives them back to the engine's own loop (issue 130 bisect). |
| `TLG_VKB_PAR_GCHUNKS` | number of chunks (default 2; capped by the pass workers) | test | How many chunks a split G-buffer worker pass is cut into (equal shares of the primitives); also live via `/test_delay?gchunks=N`. |
| `TLG_VKB_PAR_GSPLIT` | `0` = off (default on) | debug | Splits each G-buffer worker pass into chunks over both pass workers; `0` keeps the pass whole on one worker. Also live via `/test_delay?gsplit=0\|1`. |
| `TLG_VKB_PAR_INLINE` | value starting with `1` = on (default off) | debug | Runs the parallel pass worker's code on the engine's own thread, without a placeholder, to test the worker's inputs without another thread. |
| `TLG_VKB_PAR_MOVED` | value starting with `1` = on (default off) | debug | Census: before a worker pass, notes each batch's constant buffer and vertex buffer, to find what moves while the worker runs. |
| `TLG_VKB_PAR_REAL_BUFFERS` | value starting with `1` = on (default off; only with `TLG_VKB_PAR_INLINE=1`) | debug | The worker's matrices and instance data go into the engine's real buffer objects, as on the serial path, instead of the worker's own copies. |
| `TLG_VKB_PAR_REAL_RS` | value starting with `1` = on (default off; inline mode only) | debug | The worker writes its per-draw render-state buffers into the engine's real buffers instead of its own staging copies. |
| `TLG_VKB_PAR_SYNC` | value starting with `1` = on (default off) | debug | The engine's thread waits until each worker pass is done (no speed gain by design), to rule a timing race in or out. |
| `TLG_VKB_PAR_WORKERS` | 1..4 (default 2) | test | Number of worker threads that draw the parallel scene passes (shadow cascades and G-buffer). |
| `TLG_VKB_PAR_ZPASS` | value starting with `1` = on, anything else = off (default: on) | debug | Draws the shadow cascade passes (Z views 1 and 2) on the parallel pass workers; `0` gives them back to the engine's own loop. |
| `TLG_VKB_PASS_DUMP` | value starting with `1` = on (default off) | debug | Writes the GPU pass timings of about one frame (after 9,000 timed submissions) to a dump file; turns the detailed GPU timestamps on. |
| `TLG_VKB_PASS_STATS` | value starting with `1` = on (default off) | debug | Collects GPU pipeline statistics per pass (query pools); turns the detailed GPU timestamps on. |
| `TLG_VKB_PASS_TIMES` | value starting with `1` = on (default off) | debug | Times each engine pass function (Z, G-buffer, forward, decal) from entry to exit, with its draws and dispatches; shown under `pass_times` in `/stats`. |
| `TLG_VKB_PE_VERIFY` | list of pass codes: `sv`, `vl`, `tc`, `pf`, `lv` (default empty = off) | debug | For each named post-effect compute pass, the engine's own code runs too and our result is compared with it. |
| `TLG_VKB_PICTURE_SETTINGS` | letters of `f` (FSR 3.1 fallback), `s` (sharpening), `b` (scene bias), `a` (anisotropic filtering); `0` = none; empty or `1` = all (default `fsba`) | debug | Which picture settings the new engine applies; leave letters out to bisect a picture difference. |
| `TLG_VKB_PIPELINE_WARM` | `0` = off (default on) | debug | After the shader pre-build, a background thread builds each listed pipeline once so the driver has it cached when the game needs it ("Building shaders NN%"). |
| `TLG_VKB_PROBE_VERIFY` | value starting with `1` = on (default off) | debug | Our probe/cell layout is worked out without writing, the engine runs the tick, and the next tick compares the cells' segments. |
| `TLG_VKB_R7_VERIFY` | value starting with `1` = on (default off) | debug | On each hit of the record-mode pipeline cache, also runs the slow path and counts disagreements. |
| `TLG_VKB_READS_OUT_OF_BRANCH` | `0` = off (default on) | debug | Shader translation moves texture reads with automatic level choice out of per-pixel branches (issue 75); `0` = the old translation. |
| `TLG_VKB_RECORDER` | `0` = off (default on; `TLG_VKB_OVERLAP=0` also turns it off) | debug | Records the Vulkan commands on our own recording thread; `0` runs every job at once on the calling thread. |
| `TLG_VKB_RECORDERS` | 1..4 (default 2) | test | Number of recording threads; the recorder thread becomes the resolver and hands whole submissions to them in turn. `1` = single recorder. |
| `TLG_VKB_RECORDER_SPIN_NS` | nanoseconds, 0 = off (default 0) | test | Adds that much busy time per draw job on the recording thread, to see if it is on the frame's critical path. |
| `TLG_VKB_REFUSE_PIPELINE` | comma list of hex shader program hashes (default unset = off) | test | New engine: a graphics pipeline with a vertex or pixel shader on the list is treated as refused by the driver, to prove the refusal path: one error line per pipeline, the pipeline is not retried, its draws are skipped and counted (`/stats` new engine `skipped.not_compiled`). Read once at start. |
| `TLG_VKB_REFUSE_PIPELINE_AT` | `set_layout`, `layout` or `pipeline` (default `pipeline`) | test | The build step at which `TLG_VKB_REFUSE_PIPELINE` forces the refusal: descriptor set layout, pipeline layout or the pipeline itself. Read once. |
| `TLG_VKB_RESOLVER_SPIN` | pause iterations, 0 = off (default 500) | test | How long the resolver spins on its queue before sleeping, saving the render thread a wake-up call. Live: `/test_delay?resolver_spin=`. |
| `TLG_VKB_RS_DUMP` | text containing `s8` = on (default off) | debug | Dumps the cascade shadow constants' inputs and the engine's block for a few frames to `user/log/s8_dump.bin`. |
| `TLG_VKB_RS_VERIFY` | list of step codes: `s3`, `s4`, `s8`, `s12`, `s17` (default empty = off) | debug | For each named render-scene step, the engine's code runs too and our result is compared with it. |
| `TLG_VKB_SHADER_LIST` | file path; `0` = no list (default `shader-list/shaders.tlgsl` next to the executable or one folder up) | test | Which shader list the new engine's shader pre-build and pipeline warm-up use. |
| `TLG_VKB_SHADER_PREBUILD_DELAY_MS` | milliseconds (default unset = no delay) | test | Holds the background shader pre-build back that long, to test the stage-load waits. |
| `TLG_VKB_SHADER_PREBUILD_ENTRY_S` | seconds, 1..3600 (default 30) | test | A pre-build process stuck that long on one entry is restarted without it. |
| `TLG_VKB_SHADER_PREBUILD_JOBS` | number of processes, 1..32 (default half the CPU threads, at most 8) | test | How many shader pre-build processes run in parallel. |
| `TLG_VKB_SHADER_PREBUILD_PART_S` | seconds, 1..86400 (default 600) | test | A pre-build process running longer than this is stopped; its part goes on at the next start. |
| `TLG_VKB_SHADER_PREBUILD_TEST_STOP` | `<recipe file>.vkr:crash\|hang` or `<entry>:crash\|hang` (default unset) | test | Makes a pre-build process crash or hang at that recipe or entry, to prove a failing build never stops the game. |
| `TLG_VKB_SHADER_PREBUILD_WAIT_S` | seconds, 0..3600 (default 120) | test | Longest time a stage load waits for the background shader pre-build and the pipelines made from it. |
| `TLG_VKB_SHADER_RECIPES` | `0` = off (default on) | debug | Records shader recipes into `<serial>-vkb-recipes` and imports them for the pre-build; `0` = none recorded or imported. |
| `TLG_VKB_SMAA` | `0` = off (default on) | debug | The new engine draws the menu's SMAA 1x filter; `0` = no SMAA and the menu row is greyed. |
| `TLG_VKB_SMAA_ROW_OFF` | `0` = off (default on) | debug | With the anti-aliasing row on Off, the game's own SMAA is cleared too; `0` = the old rule (cleared only while our AA runs). |
| `TLG_VKB_SPLICE_AHEAD` | `0` = off (default on) | debug | The resolver does not wait at a worker pass that is still being made; `0` = it waits at each placeholder. Also live via `/test_delay?ahead=0\|1`. |
| `TLG_VKB_SPLIT` | jobs per submission, 0 = off (default 512; only with the recorder on) | test | The recording thread submits after that many jobs so the GPU starts on the frame early. |
| `TLG_VKB_STAMPS` | value starting with `1` = on (default off) | debug | Turns on the detailed GPU timestamps (per kind, pass and dispatch) for the whole run; costs about 0.9 ms of GPU time a frame. |
| `TLG_VKB_TAA` | `0` = off (default on) | debug | The new engine's TAA (at native size); `0` = TAA falls back to FSR 3.1 with a fault line. |
| `TLG_VKB_TASK_RUN_CENSUS` | value starting with `1` = on (default off) | debug | Notes each task the game's scheduler runs, by name and run function. |
| `TLG_VKB_TEST_NARROW_DST` | value starting with `1` = on (default off) | test | Barriers wait only in the stages of the conflicting command; not correct, for measuring only. |
| `TLG_VKB_TEST_SKIP_ASYNC_HASHES` | comma list of shader hashes in hex (default empty) | test | Skips the async compute dispatches of those shaders (wrong picture). |
| `TLG_VKB_TEST_SKIP_CS_WAW` | value starting with `1` = on (default off) | test | Skips the barrier between compute buffer write-after-write pairs, for measuring only. Also live via `/test_delay?no_cs_waw=1`. |
| `TLG_VKB_TEST_SKIP_HASHES` | comma list of shader hashes in hex (default empty) | test | Skips the device-context compute dispatches of those shaders (wrong picture). |
| `TLG_VKB_TIMES` | value starting with `1` = on (default off) | debug | Turns on the per-draw and per-dispatch capture timers (they cost about 0.2 us per draw). |
| `TLG_VKB_TRANSLATE_FAST` | `0` = off (default on) | debug | Faster shader translation that gives the same output word for word; `0` = the slower path. |
| `TLG_VKB_UPSCALE` | `0` = off (default on) | debug | The new engine renders at the Quality row's size and upscales (DLSS / FSR); `0` = renders at output size and the menu rows are greyed. Read by the game and the launcher. |
| `TLG_VKB_WORK_CENSUS` | value starting with `1` = on (default off) | debug | Counts every engine work call the hooks see (fills, copies, clears, draws, dispatches) by kind, call site and bytes. |
| `TLG_VKB_XESS` | `0` = off (default on; Windows) | debug | The new engine runs XeSS native AA when chosen; `0` = FSR 3.1 with a notice. |
| `TLG_WET_GEN` | `0` = off, other values = on (default on with the new engine or our pass loops) | debug | Our own loop for the wet pass replaces the engine's; `0` gives it back. |
| `TLG_X_CTX_CENSUS` | value starting with `1` = on (default off) | debug | Experiment: arms write watches on the engine's draw context fields in rounds and writes the writing instructions to `user/log/ctx_writers.json`. |
| `TLG_ZPASS_GEN` | `0` = off, other values = on (default on) | debug | Our generator draws the Z passes instead of the engine's depth loop; a pass it declines runs the engine's loop. |
| `TLG_ZPASS_GEN_VIEWS` | list of view types, `,` or `+` separated (default `0,1,2,5,6,7`; `1,2` under the new engine with the engine's pass loops) | debug | Which Z pass view types the Z pass generator handles. |
| `TLG_FG_BLUR_HALF` | `0` = off (default on) | debug | New engine: the game's motion blur is halved while frame generation shows a made-up frame between every two game frames; 0 = the full blur. |
| `TLG_FSR_FG_HUDLESS` | `0` = off (default on) | debug | New engine, FSR frame generation: hands over the frame without the interface as an input; 0 = only the display buffer. |
| `TLG_REFLEX` | unset = the NVIDIA Reflex setting (tlg.ini `nvidia_reflex`, default off); `0` off; `1` on; `boost` on with the driver's clock boost | player | Sets the NVIDIA Reflex setting at start; the menus change it live afterwards. On in any case while DLSS frame generation runs, which needs it. |
| `TLG_VKB_HDR_UI` | `0` = off (default on) | debug | New engine, HDR output with a render size below the output: the interface drawn into the render-size frame is drawn at the output size (no big, cut-off text), whether the AA upscales that frame or not (see `TLG_VKB_HDR_UI_ENLARGE`); 0 = the old way. |
| `TLG_VKB_HDR_UI_ENLARGE` | `0` = off (default on) | debug | New engine, issue 347: with HDR output and a render size below the output, a frame the AA does not upscale (AA off, a failed AA, no scene frame before the interface: start logos, menus, loading) is enlarged plainly for the interface, so it is not drawn too big and off centre. Counters `/stats` vkb.graphics.aa.hdr_ui_enlarge: `frames` (enlarged), `refused_image` / `refused_format` / `refused_output_image` / `refused_output_size`, `interface_frames_used` / `interface_frames_unused`, `hdr_output_passes`, `game_hdr` (the game chose HDR output), `interface_draws_left_small` (the fault itself: HDR interface draws left in the render-size frame), `interface_draws_lost_no_depth`; such frames no longer count in `upscale.enlarge_aa_not_upscaling`. 0 = only frames the AA upscales (before issue 347). |

## Launcher, build and packaging

Read by the launcher, build.sh and the packaging and test scripts, not by the game itself.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_BUNDLED_VK_DRIVER_FILES` | colon-separated ICD json paths (default unset) | build | Becomes VK_DRIVER_FILES (after a found host NVIDIA ICD) unless VK_DRIVER_FILES/VK_ICD_FILENAMES are set; set by the packaged Linux launch. |
| `TLG_DATA_DIR` | path (default $XDG_DATA_HOME/tlg or ~/.local/share/tlg) | player | AppImage data folder; tlg_vulkan.py keeps its NVIDIA ICD symlink cache there. |
| `TLG_DERIVED` | comma-separated variable names (written by the launcher, currently TLG_RENDER_RESOLUTION) | player | Internal: on "Apply and restart" these variables are removed so the launcher derives them again. |
| `TLG_FPS` | 30 \| 60 \| unlocked (launcher's frame_rate, default 30) | test | Launcher: frame-rate mode of the launch; wins over the launcher setting. Picks the engine frame-rate patches. |
| `TLG_FPS_PATCHES` | comma-separated patch names; unknown ignored; empty = mode's own list | test | Replaces the frame-rate mode's eboot patch list, for measurements. |
| `TLG_FSR4_MODELS` | space-separated models (default `native quality balanced performance ultraperf drs`; packages use `native`) | build | Which FSR 4 v07 models fetch_fsr4_assets.sh downloads. |
| `TLG_FSR4_TIERS` | space-separated tiers (default `1080 2160`) | build | Which FSR 4 output-size tiers fetch_fsr4_assets.sh downloads. |
| `TLG_GAME_DIR` | path (default: game folder setting) | player | Overrides the game folder; tlg_run always honours it, the Tk launcher only under RecompLauncher (which sets it). |
| `TLG_INSTALL` | path (unset: --install is required) | test | Scene check (tools/scene-check): default game install folder when --install is not given. |
| `TLG_IN_NIX_SHELL` | any non-empty value (script sets 1 itself) | build | Tells build.sh it already re-ran inside nix-shell. |
| `TLG_LTO` | CMake bool ON/OFF (default OFF on Windows/MSYS2, ON on Linux) | build | Passed to CMake as -DTLG_LTO: link-time optimization of the GPU library. |
| `TLG_MODS_CONFIG` | path (default <user dir>/mods.json) | test | File holding which cheat mods are enabled or disabled. |
| `TLG_PROC` | process name (default `tlg-probe`) | test | Name of the game process `tools/vkb-sweep/memsample.sh` samples for its once-a-second memory log. |
| `TLG_NGS2` | native \| hle (set by the launcher) | player | Audio mixer: the port's own mixer (hle, the default) or the console's firmware module (native: Native audio is on and libSceNgs2.sprx is there). TLG_NGS2=hle before launch also turns native audio off. |
| `TLG_NVIDIA_LIB_DIR` | path (default unset) | player | Extra folder searched first for the host NVIDIA Vulkan driver library by the Linux package. |
| `TLG_PACKAGE_NAME` | name (default $PORT_SLUG-linux-x86_64 / $PORT_SLUG-windows-x86_64) | build | Name of the package folder and archive made by packaging/*/package.sh. |
| `TLG_PGO` | generate \| merge \| use \| off (default: use when the profile exists) | build | build.sh: profile-guided build of the GPU library (instrumented build, merge the recordings into pgo/tlggpu.profdata, or use that profile). |
| `TLG_REQUIRE_DLSS` | 1 (default) / 0 | build | Packaging fails if the DLSS bridge/runtime is missing from out/; 0 packages without DLAA. |
| `TLG_RESOLUTION` | WxH (launcher's resolution, default 1920x1080) | test | Launcher: render and output size of the launch; wins over the launcher setting. Picks the resolution patch. |
| `TLG_SKIP_LOGOS` | exactly `1` = on (default off) | test | Patches the eboot to skip the start logos, like --skip-logos/skip_logos; set by benchmark and scene_check. |
| `TLG_SPEC_HIDDEN` | space-separated module names (required) | build | Hidden imports for the PyInstaller-frozen launcher (packaging/launcher.spec). |
| `TLG_SPEC_ICON` | .ico path (optional, Windows) | build | Icon of the frozen launcher executable. |
| `TLG_SPEC_NAME` | name (required) | build | Name of the frozen launcher executable. |
| `TLG_SPEC_ROOT` | path to port/ (required) | build | Root folder PyInstaller freezes the launcher from. |
| `TLG_SPEC_TK` | file name (required) | build | Launcher script under launcher/ that PyInstaller freezes. |
| `TLG_TEST_NO_GPU` | any non-empty value (default unset) | build | `build.sh --test` skips CMake tests that need a GPU (ctest -LE gpu), for CI. |
| `TLG_TEXPACK_KIT_URL` | URL or local folder (default github.com/tabnul/ps4-texturepack-generator/releases/download/kit-v1) | test | Where the texture-pack builder downloads its kit from. |
| `TLG_LAUNCHER_NOTICE` | `0` = off (default on) | debug | The launcher's one-time message to a player who had the Classic Engine selected: it is gone, the game runs on the Arico Engine (settings.json `classic_notice_shown`). `0`: never shown (the tests set it: a message box waits for a click). |
| `TLG_LAUNCHER_XIM` | 1 / 0; unset = automatic | player | The Tk launcher's X input method (XIM): on to type with an input-method engine (Chinese, Japanese, Korean) in its fields, off for a fast start. Automatic: on only when the desktop has such an engine set up (GNOME input sources, ibus preload engines, fcitx profile; not known: off on Wayland, on on X11). With ibus behind XWayland, XIM held the window back for about a minute (launcher/input_method.py). |
| `TLG_USER_DIR` | path (default: pointer file, else <port>/user) | player | Data folder for saves, tlg.ini, mods and caches; wins over the pointer file; tests set it. |
| `TLG_VULKANINFO` | program (default `vulkaninfo`) | debug | vulkaninfo program used for VRAM heaps, the report page and --vulkan-info. |
| `TLG_VKB_UI_CANVAS` | `0` = off (default on; new engine only) | debug | The launcher lays the interface out on a canvas of the frame's shape for frames taller than 16:9; `0` = the 1920x1080 interface stretched. |
| `TLG_VKB_UI_HINT_EDGE` | `0` = off (default on; new engine only) | debug | The launcher anchors hint boxes to the right edge on frames wider than 16:9; `0` = where a 1920-wide layout puts them. |
| `TLG_PORT_DIR` | path (default: found next to the launcher) | test | QML launcher outside a release: the port folder to use. |
