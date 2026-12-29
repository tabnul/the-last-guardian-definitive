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
| `TLG_BIND_GUARD` | 0 = off, 1 = fix, other numbers = log only (default 1) | debug | Load-crash guard: asks the render thread to refresh a job's bindings again so it never binds freed memory; launcher Debug > Flags can turn it off. With the new engine it runs since 2026-12-25 (issue 59). |
| `TLG_CLOBBER_RED_ZONE` | bytes; 1 = 128, 2..65536 as given, else off (default off; Linux only) | test | After each handled fault, zeroes that many bytes below the game's stack pointer, to reproduce the Windows red-zone corruption on Linux. |
| `TLG_CPU_CHECK` | `0` = skip (default on) | debug | `0` skips the start-up check that the CPU has the instruction sets the game code needs. |
| `TLG_DECK_ECHO` | `0` = off (default on) | test | Steam Deck in Desktop Mode: once the Deck's own controls are used, the keys and mouse Steam's desktop layout makes of them are ignored, until a letter or number key is pressed on a real keyboard. |
| `TLG_DMEM_MB` | MiB, 5056..16384; outside that or unset = 5056 | player | Direct memory size reported to the game; set by the launcher when the larger graphics heap is applied. |
| `TLG_FILE_DIRECT` | value starting with `1` = on (default off) | test | Game file reads go straight into the game's buffer, falling back to the bounce buffer on a fault or short read. |
| `TLG_FREEZE_REPORT_SECONDS` | seconds, 0 = off (default 10; only with the GPU on) | debug | After that many seconds without a new frame, writes every thread's wait, position and call stack to the log. |
| `TLG_GAME_NOTES` | value starting with `0` = off (default on) | debug | Turns known-harmless game console errors (unshipped shader cache variants) into one info note per name; 0 writes the game's text unchanged. |
| `TLG_GAME_FIXES` | `0` = none; `-name,-name` = all but those (default: all on) | debug | Corrects faults of the game itself in its code at load: `src/game_fixes.c` lists them with their names. The log says how many are on. |
| `TLG_GPU_ID` | graphics card index; unset or negative = automatic (default -1) | player | Which graphics card the game uses (index in Vulkan's list); set by the launcher when a card is chosen. |
| `TLG_DISPLAY` | monitor name as SDL gives it; unset = the main display (unset) | player | The monitor the game opens on (launcher: Video > Monitor; `tlg-pad-tool --displays` lists the names). A monitor that is not connected falls back to the main display with a log line. |
| `TLG_DISPLAY_INDEX` | index in SDL's display list; unset or negative = none (unset) | player | With `TLG_DISPLAY`: picks between two monitors of the same name; used only while the display at that index still has that name. |
| `TLG_HEIGHT_PULL` | 0 (or any non-number) = off (default on) | debug | #122 fix: scales the boy's and Trico's height pull to the frame time above 30 FPS, so the boy can crouch under the slanted rock. |
| `TLG_IME_TEXT` | text (default unset) | test | Every text-entry dialog completes at once with this text instead of opening on screen. |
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
| `TLG_NGS2_RECORD` | file path (default unset = off) | debug | Records every call to the built-in sound mixer with its data. `tests/ngs2_replay.c` plays it back without the game, to time the mixer and compare two versions sample by sample. Holds game sounds: never publish it. |
| `TLG_PAD_FILE` | file path (default unset = off) | test | Scripted input: button names, stick values and motion tokens in this file are held while listed; re-read when it changes. |
| `TLG_PAD_GUID` | SDL controller GUID, or `auto`/empty (default `auto`) | player | Only this controller is read, others ignored; set by the launcher's Controller page. |
| `TLG_PAD_MAP` | comma list `<ps4 button>=<SDL gamepad button>`, `\|` for several, `none` (default: built-in layout) | player | Gamepad button remap; set by the launcher from its pad_map setting. |
| `TLG_PAD_RECORD` | file path (default unset = off) | test | F9 starts and stops recording the pad state with timestamps into this file. |
| `TLG_PAD_REPLAY` | file path (default unset) | test | Plays back a TLG_PAD_RECORD recording once the token `replay` appears in TLG_PAD_FILE. |
| `TLG_RED_ZONE_REWRITE` | `0` = off, `1` = on (default on Windows, off on Linux) | test | Protects data the game keeps just below its stack pointer from Windows' fault handling (#29, #41); the launcher reads it to build the table. |
| `TLG_REINIT_LOCK` | 0 (or any non-number) = off, 2 = without the seven builds in the refresh, as before 2026-12-25 (default 1 = all) | debug | #19 load-crash fix: one lock around a buffer re-init and the render thread's rebuild of it; launcher Debug > Flags can turn it off. |
| `TLG_RESTART_COMMAND` | command line (default unset = no restart) | player | Command the game runs to restart itself (settings needing a restart, end credits); set by the launcher, empty in benchmarks so the game exits instead. |
| `TLG_SAVE_TOAST` | `0` = off (default on) | player | Shows "Game saved" in the corner after each save. |
| `TLG_DIRECT_WAIT` | `1` = on (default off) | speed | The game's semaphores, event flags, mutexes and condition variables sleep and wake on a word (WaitOnAddress / futex); the wake comes after the unlock. Needs `TLG_SEMA_FAST`. With a graphics card of its own, 12 or more processor threads and none of `TLG_DIRECT_WAIT`, `TLG_HAVOK_SPIN_US` and `TLG_MUTEX_LOOKS` set, the semaphores alone sleep on a word by themselves. |
| `TLG_HAVOK_SPIN_US` | microseconds (default 50 with a graphics card of its own and 12 or more processor threads, else 0) | speed | How long a physics thread (hkSemaphore) stays awake before it sleeps: between the parts of a step the next work comes within tens of microseconds. Live: `/test_delay?havok_spin=`. |
| `TLG_MUTEX_LOOKS` | number of looks (default 300 where `TLG_HAVOK_SPIN_US` is 50 by itself, else 0) | speed | How often a thread looks at a taken mutex of the game (one pause each) before it sleeps. Live: `/test_delay?mutex_looks=`; semaphores that sleep on a word: `/test_delay?sema_direct=1`. |
| `TLG_SEMA_FAST` | value starting with `0` = off (default on) | debug | #41 fast semaphores: each has its own lock and an ID table; launcher Debug > Flags can turn it off. |
| `TLG_SENSOR_MODE` | value starting with `1` = on (default off) | player | Allows sensor mode, where L3+R3 or TLG_MOTION_BUTTON toggles stick-driven tilt and shake for motion prompts. |
| `TLG_STICK_DEADZONE` | fraction 0..0.5 (default 0.10) | player | Stick dead zone against drift; rest of the range is rescaled; set by the launcher from its stick_deadzone percent. It is the whole dead zone: the game's own 25 % is taken out where the sticks are handed to the game (issue 351). |
| `TLG_STICK_DEADZONE_RIGHT` | fraction 0..0.5 (default: same as TLG_STICK_DEADZONE) | player | Separate dead zone for the right stick; set by the launcher. |
| `TLG_VSYNC` | `0` = off, other value = on (default unset = the launcher's setting) | test | VSync for this start, without changing the setting. Read by the launcher. |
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
| `TLG_AUTO_START` | `0` = off, any other value = on (default off; on with `TLG_HEADLESS`) | test | Presses Cross on the title and menu screens until Continue is chosen. The launcher's auto_continue setting sets it to `1`. |
| `TLG_AUTO_START_GAP` | ms > 0 (default 2500) | test | Time between the auto-start Cross presses. |
| `TLG_AUTO_START_LIMIT` | seconds > 0 (default 300) | test | Auto start gives up after this long. |
| `TLG_GAME_STEP` | `raw` \| `auto`; anything else = the game's own step (default; the launcher sets `raw` for Unlocked and `auto` for 120) | player | `raw` moves the world by the real frame time; `auto` uses the game's step while it holds the frame rate and the real time below it. |
| `TLG_GAME_STEP_AVG` | N, 1..8 (default 3) | test | The shared game step is the average of the last N raw steps; `1` = the raw step. |
| `TLG_HEADLESS` | any value except empty or `0` = on (default off) | test | Hidden window that never takes focus; implies auto start. The launcher clears the restart command. |
| `TLG_HOOK_RIP_RELATIVE` | `0` = off (default on) | debug | Code hooks may move RIP-relative instructions, with the displacement fixed. |
| `TLG_HOOK_MAP` | `1` = on (default off) | debug | The log says which address of ours belongs to which hook (for profiles). |
| `TLG_HRTIMER_CENSUS` | `1` = on (default off) | debug | Census of short high-resolution timer waits per thread, logged every 4096 waits. |
| `TLG_NEW_ENGINE` | `1` = on (default off) | test | The new engine for the game step (`gpu/native/new_engine`): our own scheduler runs the game's jobs and starts the tasks of a step. An experiment: not played by a person yet. Report: `/new_engine` on the debug server. |
| `TLG_NE_ORDER` | `game`, `safe` or `new` (default `game`) | test | New engine: whose order the tasks of a step follow. `game`: the game's own; `safe`: ours with every order nobody has judged yet kept; `new`: ours (no gain, crashed once). Live: `/new_engine?order=`. |
| `TLG_NE_PARTS` | sum of `1` = places, `4` = slices, `8` = main thread works, `16` = deciding part of the animation, `32` = bodies around the physics, `64` = scripts, `128` = draw batches, `256` = AI, `512` = animation, `1024` = materials, `4096` = Trico's movement modules and the errands of the game's helper thread (`/new_engine?modules=`: 1 errands on our workers, 2 clip variables remembered, 4 rotation logarithm, 8 surfaces around Trico), `8192` = the boy's late step (`/new_engine?late=`: 1 ray batches, 2 two shape casts side by side), `16384` = waits (lock retries of 100 us look again after 2, 4, 8 ... us, `/new_engine?retry_first_ns=`), `32768` = bird head ray trace and segment lists in more portions (off; `/new_engine?birds=1` trace, `2` segments, `birds_check=1`), `262144` = probe of the physics step's Havok tasks (off; only looks; `tools/havok_show.py "http://127.0.0.1:7777/new_engine?havok=1"` prints the critical path; `/new_engine?havok=0` collects again), `524288` = the game camera's eight target probe rays side by side (off; `/new_engine?camera_check=1` casts them both ways and compares; `camera` in the report) (default 1144805 = all but 8, 16, 32768, 131072, 262144, 524288, 2097152 and 4194304; 8 must stay off: the game crashes when the boy takes hold of Trico) | test | New engine: which parts are on besides scheduler and plan. 1: one flat list of all objects, only what changed; 4: the walks over the bodies before and after the physics in portions for free threads; 8: the main thread runs jobs too while a step runs; 16: which state each state machine of a character's animation is in and the pose steps that follow are decided by our own code (`decide.cpp`; off); `/new_engine?decide_check=1` makes the game's code answer the questions, choose the next states and give the variables their values as well and compares (`decide` in the report: `answers_wrong`, `choices_wrong`, `values_wrong`, `entrance_lists_wrong` must stay 0; slow); 32: the bodies before and after the physics shared out by our own workers instead of the game's jobs, and the flat list also at the end of the physics; 64: the scripts read and write the game's objects without the game's detour over the list of all names, and without the clock reads of its statistics. Live: `/new_engine?parts=`, `/new_engine?script_check=1` compares every answer with the game's own. 128: the draw batches of SceneDraw are made by all free threads, the same bytes as before (`/new_engine?scene_check=1` compares). 1024: the constants of the materials are written only when they change (PrepareMaterial); check: `/new_engine?material_check=1`. `65536` = a character's step after the physics (`/new_engine?after=`: 1 skins with one walk and shared out, 2 the limp body blended into the pose; check `after_check=1`). Further parts, off: `131072` = the small walks around the physics on the calling thread. `4096` also: `/new_engine?modules=16` Trico's four paws beside each other (off). `1048576` = our own loop for the game's scripts (on; the rare commands run in a copy of the game's loop; `/new_engine?machine_check=1` compares every command, slow; `machine_count=1` counts them). `2097152` = the walk over all physics objects at the step's end asks for them ahead of time (off; `/new_engine?walk_check=1` walks the game's way as well; report `bodies.step_list`). `4194304` = the culling's draw lists sorted side by side, the camera view's by a free worker as soon as its cull jobs are done; also no reference pair around occluder sources that are none (off; `/new_engine?sorts_check=1` sorts each list again by itself and compares the bytes; report `sorts`). |
| `TLG_NE_WAKE` | bits (default 0) | test | New engine: how sleeping workers are called. `1` = a shared-out call wakes one for every piece nobody is looking for, `2` = whoever takes work and leaves some behind calls the next, `4` = up to `/new_engine?hold=` workers (2) stay awake up to `hold_us` (200) in a step. Live: `/new_engine?wake=`; report `workers`: `woke_after`, `piece_began_after`, `first_helper_after`, `at_put`, `spun_ms`, `held_ms`. |
| `TLG_NE_SPIN_US` | microseconds (default 10) | test | New engine: how long a thread without work stays awake while a step runs; 0 = asleep at once. Live: `/new_engine?spin=`; the main thread's seat alone: `/new_engine?main_spin=`. |
| live only: `/new_engine?...` | numbers | test | `hold=` / `hold_us=` (with `wake=4`), `body_helpers=` (helpers for the three walks, one digit each, default 330), `ai_work=` (bits, 215: 1 names, 2 clean-up rests, 4 nearest polygon, 16 strings, 32 script table nodes (off), 64 searches, 128 camera), `anim_work=` (bits, default all), `gc_rest_kb=` (0: a quarter more memory); compare with the game: `ai_check=1`, `anim_check=1`, `modules_check=1`. |
| `TLG_NE_STEP_TIME` | `1` = on (default off) | debug | Times every game step, also with the new engine off (`/new_engine?lengths=1`), and the parts of SceneDraw (`/new_engine?scene=1`). |
| `TLG_VKB_QUESTION_FIRST` | `0` = off, `1` = on (default: on with `TLG_NEW_ENGINE=1`, else off) | test | The game's physics question goes to the graphics card in front of the picture work that is not sent yet, as on the console's second queue, so the next step waits less for the answer. Goes the usual way when older physics work or a first upload is not sent yet; the log warns if it ever shares memory with work it passed. Live: `/test_delay?question_first=`. |
| `TLG_BOY_JOG_TRAP` | `0` off, `1` on, `test` = any standing still counts (default: on with the new engine or `TLG_GRIP_LOG`, else off) | debug | Writes `user/log/jog_trap.txt` when the boy stands still while the stick is pushed (fork issue 87). |
| `TLG_BOY_LOST_AGAIN` | `0` = off (on) | debug | "No soldier sees the boy any more" is said again once a second while it is true, so that a lost message does not leave him in his emergency pose (fork issue 87). |
| `TLG_VKB_COMPUTE_THREAD` | `3` by itself (default with 12 or more processor threads, else `0`: on while the drawing thread works more than 88 % of the time, off again below 82 %), `0` off, `1` on, `2` also checks | speed | Runs of compute jobs are made on a thread of their own; the drawing thread only copies what they read. Live: `/test_delay?compute_thread=`; counters: `/stats` vkb.compute.compute_thread. How long it looks for work before sleeping (pause iterations, default 2000): `/test_delay?compute_spin=`. |
| `TLG_VKB_QUESTION_PRIORITY` | `0` (default), `1`, `2` | test | The physics question's own queue on the card (`TLG_VKB_QUESTION_WAYS` bit 64): 1 it goes before the picture's work (high), 2 before everything (realtime). Refused by the system = as the others, said in the log. Read once, when the device is made. |
| `TLG_VKB_QUESTION_WAYS` | bits (default 3705 with `TLG_VKB_QUESTION_FIRST`, 20093 with a card of its own and 12 or more processor threads, 3641 on a card inside the processor, else 0) | test | How the physics question goes first. 1: its jobs are recorded while the game still asks; 2: it does not wait for the picture on the card, only for work it needs; 4: its thread watches for the end instead of sleeping; 8: the jobs of one group (rays, boxes) run together on the card, as on the console; 16: the call that shows a picture gives way (0.3 ms at most); 32: only the filled part of the result lists is copied back; 64: over a compute queue of its own, beside the picture; 128: box hits of one group under one lock; 256: its thread is woken when the game begins to ask; 512: its go does not wait for the drawing passes our helper threads still prepare (0.6 ms in spears at full speed); 1024: our reader takes all box hits of a pass at once; 2048: old command buffers are freed after the send. Live: `/test_delay?question_ways=`; `/test_delay?question_check=1` works every question out twice and compares the hits. How long `vkb:Question` looks for the next job before sleeping (pause iterations, default 20000): `/test_delay?question_spin=`. Off by default: 4096: the thread opens its next command buffer when a question is over; 8192: the lists of hits are copied back beside the next jobs. |
| `TLG_VKB_QUESTION_LANE` | `0` / `1` (default: `1` with `TLG_NEW_ENGINE=1`, else `0`) | test | Is the physics question's own compute queue made (`TLG_VKB_QUESTION_WAYS` bit 64 needs it). |
| `TLG_JOB_BLOCKED_SLEEP` | `1` = on, `0` = off (default: on with the integrated engine preset, else off; launcher debug flag "Workers sleep while blocked", ticked by the Steam Deck entries) | player | When only parked jobs are left, one worker watches and the others sleep. Slower on a desktop PC; on the Steam Deck about +14% FPS on average (processor and graphics share one power budget). Use with `TLG_SR2_EDGE`. |
| `TLG_SR2_EDGE` | `1` = on, `0` = off (default: as `TLG_JOB_BLOCKED_SLEEP`, off with the new engine; launcher debug flag "Trico attachment order", ticked by the Steam Deck entries) | player | By @thearturord: makes Trico's attachment step wait until the game has reset its item table, so sleeping workers (`TLG_JOB_BLOCKED_SLEEP`) cannot change the order. |
| `TLG_LEGACY_ENGINE_LOADING` | value starting with `1` = on (default off) | debug | Gives the game's resource loading and streaming threads back to the engine. |
| `TLG_LEGACY_ENGINE_SOUND` | value starting with `1` = on (default off) | debug | Gives the game's sound engine and per-frame sound task back to the engine. |
| `TLG_LEGACY_AREA_TICK` | value starting with `1` = on (default off) | debug | Our area look values come back only with the next settings tick (every 15 frames) after a cutscene or event changes them, as before: tree shadows (Deck and Low-end PC presets) can jump out and back in. |
| `TLG_LEGACY_STICK_DEADZONE` | value starting with `1` = on (default off) | debug | The sticks go to the game as they are, so the stick dead zone adds to the game's own 25 % (0 % acts as 25 %, 50 % as 62.5 %), as before issue 351. |
| `TLG_LOG` | comma list `<category>:<level>`, categories CP, RASTER, UPLOAD, IMAGE, BUFFER, GEN, HOOK, GATE, PRESENT, GPU, RUNTIME, SAVE or ALL; levels error, warn, info, trace (default: every category warn) | debug | Log level per category of the renderer's own log (e.g. `GEN:trace,ALL:info`). |
| `TLG_PAD_REPLAY_AFTER` | `<event text>@<ms>` (default unset) | test | The pad replay starts that many ms after the first timeline event containing the text, instead of waiting for `replay` in TLG_PAD_FILE. |
| `TLG_PAD_REPLAY_SYNC` | timeline file of the recording (default unset = off) | test | Keeps the replay clock in step with the recorded run: at each recorded cutscene or scene event the replay time is set to the recorded time. |
| `TLG_PAD_TIMELINE` | file path (default: `<TLG_PAD_RECORD>.timeline.txt` when recording, else off) | test | Writes the game's scene, cutscene and fade events plus F9 presses and replay start, one per line with times, for pad record and replay. |
| `TLG_TRICO_BEFORE` | `0` = off (default on) | debug | Runs our version of Trico's "just-before" physics task. `0` runs the engine's own version. |
| `TLG_TRICO_BEFORE_DELAY_US` | microseconds (default none) | debug | When the engine's own just-before task runs, it busy-waits this long first, to test a timing race. |
| `TLG_TRICO_BEFORE_SKIP` | comma list of parts `a,b,c,d,f,g,h,j` (default none) | debug | Leaves out those parts of our just-before task. |
| `TLG_TRICO_PHYSICS_OFF` | comma list of `after`, `anim`, `gather`, `before` (default none) | debug | Hands those Trico physics tasks back to the engine. `TLG_LEGACY_PHYSICS=1` or `TLG_LEGACY_TRICO_PHYSICS=1` hands back all of them. |
| `TLG_TRICO_PHYSICS_VERIFY` | comma list of `after`, `anim`, `gather`, `before`, or `all` (default off) | debug | The engine's own task runs, and hooks compare our result with it on the same state. |
| `TLG_ATTACH_PULL_LIMIT` | `0` = off (default on) | debug | A held character (in Trico's mouth, in a soldier's grip) is pulled to the holding bone over a few frames, no faster than the game's mover takes, so short frames above 30 FPS no longer drop the boy. |
| `TLG_FRAME_COUNTS` | `0` = off (default on) | debug | Engine places that count updates as 30 FPS frames get the real frame time above 30 FPS; at a fixed 30 FPS the game's own code runs unchanged. |
| `TLG_WIND_STEP` | `0` = off (default on) | debug | Wind on plants, grass and meshes with bones, and on particles near Trico, moves at the 30 FPS pace above 30 FPS (corrections by tabnul). Also off with `TLG_FRAME_COUNTS=0`. Live: `/test_delay?wind_step=`; counters: `/stats` game_time.wind_step. |
| `TLG_INPUT_STICK_LOG` | `1` = on (default off) | debug | Logs the stick run counters the input update keeps at the 30 Hz pace. |
| `TLG_INPUT_STICK_RUNS` | `0` = off (default on) | debug | Keeps the stick's run counters at the game's 30 Hz pace above 30 FPS (input update). |
| `TLG_PHYSICS_CARRY` | `0` = off (default on) | debug | The physics step's dropped rest of a whole 1/360 s unit is carried into the next frame (used when the exact step is off). |
| `TLG_PHYSICS_EXACT` | `0` = off (default on) | debug | The physics world moves by the exact frame time (fractional units split into whole sub-steps); 0 = whole units with the rest carried (`TLG_PHYSICS_CARRY`). |
| `TLG_PHYSICS_ROUNDS` | `1` = one round while a step is not longer than 1/60 s and the game is not in slow motion, else as the game: `2` (default) | test | How often the physics world looks for contacts and is solved in one step. The game does it twice, each time for half the step: at 30 FPS 1/60 s each. The solver's small steps stay the same in number and length. Live: `/new_engine?rounds=`. |
| `TLG_WAIT_NAP` | `1` = on (default), `0` = off, other numbers = microseconds awake first | speed | The game's two waits for the render thread's frame data (the frame post and SceneDraw) sleep while the end is not near, by the length of the last waits, instead of keeping a whole core busy: at 30 FPS 39 % less processor time for the same pictures. Live: `/test_delay?wait_nap=`. |

## Settings, menu, Lua and overlay

Most of these override a tlg.ini key for one launch; the in-game menu and the launcher set the same keys.

| Switch | Values (default) | Kind | What it does |
|---|---|---|---|
| `TLG_WINDOW_AWAY` | any value except empty or `0` = on (default off) | test | The game window lies outside every screen, has no taskbar entry and never takes the focus. For speed tests at 4K, where a hidden window (`TLG_HEADLESS`) gives wrong numbers. |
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
| `TLG_CREDITS_FPS` | `30` \| `60` \| `unlocked` (tlg.ini `credits_fps`, default 30; the new engine, `TLG_VKB=1`: no lock) | test | Frame rate of the end credits; wins over the tlg.ini value. Used by benchmarks. The old renderer reads tlg.ini `credits_fps`; the new engine runs the credits unlocked unless this is set. |
| `TLG_LEGACY_GAME_TIME` | `1` = on; unset/other = off (default off) | test | Frame-time scaling as it was before 2026-12-25: too many ripple drops below 30 FPS, ripples that fade too slowly above it (both renderers), and environment scrolling that ignores the frame rate (new engine, `TLG_VKB=1`). For comparisons. |
| `TLG_LEGACY_JOB_DONE` | `1` = on; unset/other = off (default off) | test | New engine (`TLG_VKB=1`): the old behaviour before 2026-12-25 (issue 60), where a worker thread did not forget the character whose animation job it had finished. For comparisons. |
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
| `TLG_HDR` | 0/1 (0) | player | Overrides tlg.ini `hdr10`: use the game's HDR10 output when Windows HDR is on; read at start only. Off by default since 2026-12-28; the older key `hdr` is no longer read. |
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
| `TLG_DOOR_LABEL` | `fixed` = the place before issue 346 (default unset) | debug | Where the "PC Settings" row's text goes: by default the game's own place of the row, mapped onto the interface's area (the picture; with the normal renderer on screens taller than 16:9 its centred 16:9 box); `fixed` = fixed numbers measured at 3840x1600, scaled by the picture height (too far right on 16:9 and 16:10). |
| `TLG_FAST_LOADING` | `0` = off (default on) | player | The loading screen after Continue ends as soon as everything is loaded, with fades four times as fast. 0 = the game's own times (10 to 13 seconds at least, however fast the disk is). |
| `TLG_PAUSE_QUIT` | `0` = off (default on) | debug | The "Exit game" row under Back in the game's pause menu (issue #164; the disc's own picture and question): Yes saves the settings and closes the game; 0 leaves the pause menu untouched. |
| `TLG_PERF_DIAG` | `1` = on (off) | debug | Reports where GPU waits and drains go. Launcher Advanced logging. |
| `TLG_PHYS_CORES` | `1` = on (off) | test | Sizes helper threads and spin budgets by physical cores instead of SMT threads. |
| `TLG_PICKS` | bits, sum of `1`, `2`, `4`, `8`; `0` = off (default 15 = all) | debug | Four small savings: 1 a hook's setting is read from the environment once; 2 the wetness force step is left out when no force can act; 4 engine buffers are found in a flat list; 8 a read-back is handed out without a second copy (only to the thread that made it, with the row widths and alignment of the texture's own memory). `16` added = check mode for tests: every buffer search is done both ways, the judged force list is compared with what the GPU gets, the readers are listed. Live: `/test_delay?picks=BITS`, counts: `/picks`. |
| `TLG_TRIMS` | bits, sum of `1`, `2`, `4`, `8`, `16`, `32`, `64`, `256`, `512`, `1024`, `2048`; `0` = off (default 383 = all but 512, 1024 and 2048) | debug | Small waste of issue 83: 1 the statistics of the draw path are counted by each thread for itself; 2 a thread that finds an engine lock taken pauses and yields before it sleeps; 4 the window is cleared only when the picture leaves bars; 8 the scans of the depth passes on the render thread and the pass workers run side by side; 16 a draw is recorded without the lock of the pipeline table (8 and 16 only gain together; 8 is off by default with a graphics unit inside the processor, where it costs 2 %); 32 a compute job's flat user data holds only the words its shader reads, straight from the engine's objects; 64 a particle job's record count is kept when it is written, no sampler setting for a job without samplers. 256 the C library's sort swaps 8 bytes a round instead of one (`/sort_check` compares). `128` added = check for tests: the words of 32 and 64 are also made the old way and compared (stats `vkb.compute.flat_direct`, `particle_batch`). Live: `/test_delay?trims=BITS`, counts: `/trims`. 512 (not in the default) a compute job's buffer view or buffer UAV that answered before is taken again while every word behind the answer is the same (stats `vkb.compute.remembered`). `128` added = check for tests: the words of 32 and 64 are also made the old way and compared (stats `vkb.compute.flat_direct`, `particle_batch`, `remembered`), and compute jobs that follow each other with no other stream job between them are counted (`vkb.compute.runs`). Live: `/test_delay?trims=BITS`, counts: `/trims`. 1024 memory the drawing thread needs next is fetched ahead, and passes handed to workers copy only what a draw reads. 2048 the render scene's constant buffers are written by our own code. 4096 (off) constant buffers written by our code on whole lines, with no locked instruction after the copy. 8192 (off) a compute job's shader variant is taken again while the same shader has the same objects (`128` compares). |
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
| `TLG_ENGINE_PRESET` | `auto` \| `dedicated` \| `integrated` (default `auto`: by the graphics card in use) | player | Overrides tlg.ini `engine_preset` (launcher and menu "Engine mode"): the engine's own settings for a card of its own or for graphics inside the processor (issue 88), from the next start. Not what the picture looks like. Integrated: the scans of the depth passes one after another, the physics question on the shared queue, no thread that stays awake for it, the game's workers sleep while blocked, no lanes with `TLG_CARD_LANES=1`. A switch set by hand wins over the preset. In force: `/engine_preset` and a line in the log. |
| `TLG_FEATHER_COUNT` | `100`, `50`, `33` (100) | player | Overrides tlg.ini `feather_count` (menu "Feathers"): all of the fur, every second or every third is drawn, for the camera and the lamps. Arico Engine only, live. |
| `TLG_FOG_DETAIL` | `100`, `50` (100) | player | Overrides tlg.ini `fog_detail`: the fog's cells across the picture, 128 x 72 or half of both. Arico Engine only, from the next start. |
| `TLG_SHADOW_DISTANCE` | number 0..400 (100) | player | Overrides tlg.ini `shadow_distance`: % of the game's shadow distance (menu 10..100). |
| `TLG_SHADOW_LITE` | number 0..400, meant 0/1 (0) | player | Overrides tlg.ini `shadow_lite`: 1 leaves out the closest of four sun shadow layers. |
| `TLG_SHADOW_STAGGER` | `0` \| `1` (tlg.ini `shadow_stagger`, default 0) | player | Overrides tlg.ini `shadow_stagger` (menu "Shadow timing"): Arico Engine (`TLG_VKB=1`) only, redraws the far sun shadow maps less often (nearest every frame, next every 2nd, far ones every 3rd). The Steam Deck entries turn it on. |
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
| `TLG_LEGACY_ENGINE_SCRIPTS` | value starting with `1` = on (default off) | debug | Gives the game's script tasks back to the engine. |
| `TLG_LEGACY_GC_BUDGET` | value starting with `1` = on (default off) | debug | The Lua garbage collector gets the engine's fixed 30 fps per-frame budget; by default the budget is scaled by the real frame time. |
| `TLG_LUA_INJECT` | Lua file path (default unset = off) | test | Runs that Lua file once when the first matching scene is entered, so a headless run can drive a scripted event. |
| `TLG_LUA_INJECT_SCENE` | text in a scene name (default unset = any scene) | test | With TLG_LUA_INJECT: the file runs at the first scene whose name contains this text. |
| `TLG_LUA_TIME` | value starting with `0` = off (default on) | debug | Applies the text rules of `<serial>.lua_patches.json` to the game's Lua scripts as they load (frame-counted timers fixed for high FPS); counters in /stats `lua_time`. |
| `TLG_TEST_GC_SCALE` | factor, decimal (default 1.0) | test | Scales the Lua garbage collector's per-frame time budget, to test its effect; heap size is reported to check it stays flat. |
| `TLG_UI_CANVAS` | `WxH` (default unset; the launcher sets it) | player | The UI canvas size the launcher applied. When the canvas is taller than 1080, subtitles move down by (H-1080)/2. |
| `TLG_VKB_JOB_CENSUS` | `1` = on (off) | debug | Counts per compute shader how many jobs are the same as in the picture before, and the time of each part of making a job (stats `vkb.compute.job_census`). |
| `TLG_VKB_JITTER_VIEWPORT` | `1` = on (default off) | debug | The AA jitter as a viewport shift again (the old way, for A/B against the clip-space jitter of issue #66). |
| `TLG_VKB_LATE_CHECK` | `1` = on (default off) | debug | Hashes the game memory each job reads when it is recorded and again at the game's submit; `/late_check` lists what changed in between, and the kinds of work that passed a waiting Map copy (issue 85). Slow; use it with `TLG_VKB_RING_VRAM=0`. |
| `TLG_VKB_LATE_CONTROL` | `1` = on (default off) | test | With `TLG_VKB_RELEASE_AT_SUBMIT=2`: Map copies are made at the Map again, too early; the late check must report them. |
| `TLG_VKB_LATE_FORCE` | `1` = on (default off) | test | The worst case of issue 74 on purpose: after a Map's 512-byte copy all work so far runs on the GPU before the block is filled. Slower. |
| `TLG_VKB_PAR_ARENA_BOUND` | `0` = off (default on) | debug | Sizes a G-buffer worker pass's arena from its own content (issue 323); `0` sizes it from the view's last need, as before. |
| `TLG_VKB_PIPELINE_CACHE_FILE` | `0` = off (default on) | debug | Keeps the driver's pipeline cache on disk in the user's cache folder; `0` makes every pipeline from nothing at each start. |
| `TLG_VKB_XBOX_PAD` | `0` = off (default on) | debug | The new engine swaps the game's pad button pictures for Xbox or keyboard and mouse ones when those icons are on; `0` = no swap (keyboard hints then show no keys). |
| `TLG_ANISO` | 0, 2, 4, 8 or 16 (0 = the game's own filter) | player | Overrides tlg.ini `aniso`: texture anisotropy. |
| `TLG_BRIDGE_CATCH_REACH` | metres, above 1.1 and below 10 (unset = the game's 1.1) | test | Widens the distance in the bridge scene's Lua at which Trico catches the boy. |
| `TLG_GAME_HOOKS` | `0` = off (default on) | debug | Old renderer: the game-logic fixes (Lua frame-rate rules and their hooks); 0 leaves them out (the beam slide-turn wait of the settings tick still runs). |
| `TLG_LEGACY_GATHER_UNMARK` | value starting with `1` = on (default off) | debug | Black wall patches (live issue 118, work issue 354): the old rule, where a hot or gathered readback run cleared the GPU mark of its whole run, also of pages a deferred readback still had to write back (normal renderer only; buffer_cache.cpp). |
| `TLG_LEGACY_COLUMN_CAP` | value starting with `1` = on (default off) | debug | Beam slide turns (issue #120, work issue 361): the old s14-only 30 FPS cap (only while the Lua frame-rate rules are off) instead of the wait at Trico's turn planner on every beam at every frame rate. |
| `TLG_SHADOW_SCALE` | 0, 1 or 2 (1) | player | Overrides tlg.ini `shadow_scale`: shadow map size 2048 times this value; 0 = 1024 (half, new engine only; the Classic renderer keeps 2048). |
| `TLG_LEGACY_LOWEND_SHADOW` | `1` = old; unset/other = new (default new) | test | The Low-end PC preset (and the Steam Deck entry built on it) sets Shadow resolution 1024 (`shadow_scale=0`, issue 373); `1` keeps the game's 2048 in that preset (launcher and in-game menu alike). |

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
| `TLG_LEGACY_TEXTURE_EDGES` | `1` = old way (default off) | debug | Texture cache (issue 354): a texture's bytes on a first or last page shared with other data are compared again when the texture is next used, after a write to that other data left the page unwatched; 1 = not compared (old: such a change was missed and the texture kept stale contents, often its small mips). Read at start; live: toggle file second mask bit 16384. |
| `TLG_TEXTURE_CHECK` | MiB per second; 0/unset = off | debug | Texture cache (issue 354): compares cached block-compressed textures that nothing marked for a new upload with what an upload from game memory or GPU data would give now, mip by mip, round-robin; logs each texture that differs ("Texture check: ...", mips all zero in the cache = drawn black) and a 5 s summary, and uploads it again. Live, once over all textures: toggle file second mask bit 32768. Reads every texture back (up to about 256 MB of staging memory per step in the live pass; not for low-memory machines) and changes buffer-cache state as an upload would: for tests only. |
| `TLG_TEXTURE_CHECK_REPAIR` | `0` = only report (default on) | debug | With `TLG_TEXTURE_CHECK` or the live bit: `0` leaves textures found different as they are (they keep drawing wrong), for pictures of the fault. |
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
| `TLG_A18_CENSUS` | value starting with `1` = on (default off) | debug | Counts every engine GPU allocation (garlic and onion) by the code that asked for it, keeping live bytes until the free. |
| `TLG_A18_GARLIC_FULL` | value starting with `1` = on (default off) | debug | Keeps the full garlic pool even under `TLG_VKB=1` with A18 level 7 or higher; a bisect switch. |
| `TLG_A18_L7_SKIP` | comma list of hex caller addresses (default none) | debug | At A18 level 7, allocations from these callers stay in the PS4 heaps instead of arena memory, for bisecting. |
| `TLG_AUDIT_WIDEN` | `0` = off (default on) | debug | The byte audit widens its hot range to the whole block it lies in (4 MB for dynamic arenas, 64 KB for stream copies). |
| `TLG_B6_NATIVE` | `0` = off (default on) | debug | GPU results are written back into PS4 memory only where the CPU reads them. |
| `TLG_DEFER_FREE` | frames K (default 0 = off) | debug | Holds the engine's garlic and onion heap frees for K game frames. |
| `TLG_DEFER_HEAP` | `garlic` \| `onion` \| `other` (default all) | debug | With `TLG_DEFER_FREE`, holds only the frees of this heap. |
| `TLG_DELETE_DELAY` | frames N (default 0) | debug | Adds N frames to the game's own delay before a deleted object is freed. |
| `TLG_DROP_DIRTY_APPLIES` | `0` off, `1` shadow, `2` real (default 2) | debug | A light-constant or scene-slot write to a buffer that is still marked dirty gets no batch entry. |
| `TLG_DYNAMIC_TEXTURES` | `0` off, `1` shadow, `2` real (default 2) | debug | Dynamic textures are bound from their own image by id; `0` finds them by T# address in the texture cache. |
| `TLG_F1_DIAG` | `1` = on (default off) | debug | Counts why a shader buffer binding is not bound from our own memory and logs the first examples. |
| `TLG_FINDIMM_NESTED` | `0` = off (default on) | debug | A buffer lookup walks back over overlapping registrations to find a bigger buffer that holds the whole request; `0` uses only the nearest entry (old rule, for A/B). |
| `TLG_FREE_HOLD` | `0` = off (default on) | debug | Holds each engine heap free until the raster thread is done with the submission that could still read the block. |
| `TLG_FREE_HOLD_FRAMES` | N frames, `0` = no frame rule (default 3) | debug | Also keeps freed blocks for N engine frames. |
| `TLG_FREE_HOLD_MID` | `1` = on (default off) | debug | When the heap runs dry, first releases held blocks the raster thread is done with, even before their frame rule has passed. |
| `TLG_GARLIC_LOG` | any value not starting with `0` or a space = on (default off) | debug | At every present, writes one row of `user/log/garlic_ring.csv` with the frame allocator's state next to the frame gate. |
| `TLG_HOLD_ARM_ALL` | `0` = off (default on) | debug | Releases every held block whose frame rule has passed at once, instead of one per call. |
| `TLG_HOLD_TRACE` | `1` = on (default off) | debug | Writes a line to `user/log/free_hold.csv` every 250 ms. |
| `TLG_HOLD_WAIT_OPEN` | `0` = off (default on; needs `TLG_PROGRESS_WAITS=1`) | debug | A dry heap waits for the open submission instead of releasing its blocks unsafely. |
| `TLG_ID_MARKS` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_IMAGE_BY_ID` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_IMAGE_DESC` | `0` = off (default on) | debug | Sampler settings come from the engine's sampler object. |
| `TLG_IMAGE_FROM_DESC` | `0` = off (default on) | debug | Image info is built from the engine's plain description instead of the T#. |
| `TLG_INSTANCE_SCRATCH` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_K2_CENSUS` | `1` = on (default off) | debug | Census and check of the K2 readback groups (late registrations, foreign groups). |
| `TLG_K2_TRACE_FILE` | path (default `k2_trace.txt`) | debug | Output file of the K2 census trace. |
| `TLG_LEGACY_ASYNCMAP_DEVICE` | `1` = on (default off) | debug | Keeps our device copy of a buffer the engine hands to the CPU through AsyncMap. |
| `TLG_LEGACY_ENGINE_COMPUTE_READBACKS` | value starting with `1` = on (default off) | debug | Gives the compute readbacks back to the engine. |
| `TLG_LEGACY_ENGINE_MEMORY` | value starting with `1` = on (default off) | debug | Gives the engine's GPU memory heap (Gomalloc) back to the engine. |
| `TLG_LEGACY_ENGINE_READBACKS` | value starting with `1` = on (default off) | debug | Gives the engine's GPU readbacks back to the engine. |
| `TLG_LEGACY_FILL_DOUBLING` | value starting with `1` = on (default off) | debug | Uses the old buffer fill (pattern copied once, then doubled with about 20 barriers, about 2 ms a frame). |
| `TLG_LEGACY_MOVER_IN_STREAM` | value starting with `1` = on (default off) | debug | Heap mover copies always go into the frame stream instead of the oldest open worker placeholder (the old order). |
| `TLG_LEGACY_MOVE_IN_STREAM` | value starting with `1` = on (default off) | debug | A buffer the heap mover moves is always copied in the frame stream, never right away on the CPU. |
| `TLG_LEGACY_UNDEFINED_IMAGES` | value starting with `1` = on (default off) | debug | Old path: images made without contents stay undefined instead of zeroed (issue 227: the water scenes then read leftover NaN values). |
| `TLG_LEGACY_UPLOAD_BATCH` | value starting with `1` = on (default off) | debug | Old path: new texture contents are uploaded in the batch before the frame instead of in the frame stream, and moved textures are not followed. |
| `TLG_LIFE_CENSUS` | value starting with `1` = on (default off) | debug | Counts who creates and destroys the engine's buffers and textures (thread, kind, caller); published as `life_census` in /stats. |
| `TLG_LIGHT_RING` | value starting with `0` = off (default on) | debug | Copies the light constants into a fresh frame-ring block after each write, so the raster thread never reads them while the game rewrites them; 0 = old in-place path. |
| `TLG_MAP_RING` | value starting with `0` = off (default on) | debug | Marks dynamic buffers as used at each Map so the game writes them into frame-ring memory, not in place while the raster thread may read them; 0 = old path. |
| `TLG_MAP_UPLOAD_COPY` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build (was: 0 = Map uploads through the PS4 copy program). |
| `TLG_N0_CENSUS` | value starting with `1` = on (default off) | debug | Counters only: memory sync and page-copy calls per caller and write announcement sizes on the raster thread; published as `n0_census`. |
| `TLG_NATIVE_DATA` | value starting with `1` = on (default off) | debug | Master switch of the native data path: turns on TLG_AGAIN_SKIP, TLG_BUFFER_ID, TLG_RING_MIRROR, TLG_SYNC_BY_ID, TLG_APPLY_COALESCE and TLG_RING_FILL unless each is set by name. |
| `TLG_OBTAIN_CACHES` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build (was: 2 = the bind and obtain memos in front of ObtainBuffer). |
| `TLG_OPEN_MAP_GUARD` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_ORDERED_VIEW` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_OWN_CLOSE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Lets a buffer find its own placed memory block lazily; 0 = old path without it. |
| `TLG_OWN_EXACT_END` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Finds a buffer's own memory block by its exact end too, so buffers whose size is not a multiple of 4 bytes still match; 0 = rounded end only. |
| `TLG_OWN_GEOMETRY` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Index and vertex reads come from the buffer's own memory by id; 0 = old path through the geometry rows and ObtainBuffer. |
| `TLG_OWN_GEOMETRY_RANGE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Index reads that run past their buffer's end are served from own memory; 0 = through ObtainBuffer. |
| `TLG_OWN_IMMUTABLE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Immutable engine buffers are bound from their own placed Vulkan buffer by id; 0 = old path through rows and ObtainBuffer. |
| `TLG_OWN_INDEX_BY_ADDRESS` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Index lists of draws that name no geometry id are found by address in own memory; 0 = copied into the stream ring at every draw. |
| `TLG_OWN_LARGE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Default and dynamic engine buffers above the resident cap get their own record and are bound from their placed block; 0 = through ObtainBuffer. |
| `TLG_OWN_MEMORY_CENSUS` | value starting with `1` = on (default off) | debug | Counters only: classifies every shader buffer binding and counts writes and CPU write faults per engine buffer, to see what owning device memory needs. |
| `TLG_OWN_MUTABLE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Default and dynamic engine buffers are bound from their own placed block while no CPU bytes wait; 0 = old path through rows and ObtainBuffer. |
| `TLG_OWN_PLACE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Small reads of buffers with no own block get one placed; 0 = copied into the stream ring at every bind. |
| `TLG_OWN_RANGE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Bindings their record does not hold (caller memory, moved dynamic buffers) are served from own memory; 0 = through ObtainBuffer. |
| `TLG_OWN_SYNC` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | A dispatch read of an engine buffer with CPU bytes waiting syncs and binds its own block; 0 = old copy of the whole object in the stream ring. |
| `TLG_OWN_VERTEX_RANGE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Merged vertex ranges that run past their buffer's end are served from own memory; 0 = through ObtainBuffer. |
| `TLG_OWN_VERTEX_SLACK` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Merged vertex ranges ending up to 64 bytes past their buffer (fetch rounding) are served from own memory; 0 = through ObtainBuffer. |
| `TLG_OWN_VERTEX_SPLIT` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Merged vertex ranges are split and read from each member buffer's own memory; 0 = through ObtainBuffer. |
| `TLG_POOL_FIGURE_FIX` | value starting with `0` = off (default on) | debug | Adds the bytes our free hold keeps back to the pool's free figure the game reads, so it does not enter its low-memory path (mip cuts) needlessly. |
| `TLG_PROGRAM_CONSTS` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build (was: 0 = shader-memory constants copied into the stream ring at every bind). |
| `TLG_RAYCAST_SHADOW` | value starting with `1` = on (default off) | debug | Runs a CPU port of the ray-against-triangle shader next to the GPU one and compares the results (readback elimination step 1); counters on /raycast. |
| `TLG_RECORDING_RING` | value starting with `0` = off (default on) | debug | The three BeginRecording buffers are renamed onto fresh frame-ring blocks instead of written in place; 0 = old path. |
| `TLG_RESIDENT_BUFFERS` | value starting with `0` = off (default on) | debug | Keeps the engine's default and dynamic buffers up to TLG_RESIDENT_CAP bytes resident in the arena, found by id and served while unchanged. |
| `TLG_RESIDENT_CAP` | bytes, minimum 16 (default 262144) | debug | Size limit of buffers kept resident by TLG_RESIDENT_BUFFERS; larger ones go the TLG_OWN_LARGE way. |
| `TLG_RESOLVED_ANSWERS` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 0) | debug | 2 brings back the old answers where the front resolves an engine object per read binding and the binder takes its stream copy or resident arena; 1 only counts. |
| `TLG_RING_OUT_UNSAMPLED` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_ROW_VERSION` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_SKIN_RING` | value starting with `0` = off (default on) | debug | Skinning matrices are written into a fresh frame-ring block instead of the slot's own memory, so the raster thread never reads them mid-rewrite; 0 = old path. |
| `TLG_SKIN_RING_OUT` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_SLOT_RING` | value starting with `0` = off (default on) | debug | Copies each written scene slot into a fresh frame-ring block and points its descriptor there, instead of the raster thread reading the slot's own memory; 0 = old path. |
| `TLG_SLOT_RING_CHECK` | `1` = on (default off) | debug | Compares every such copy with its slot again before the next call and counts late writes (`slot_ring_written_after_copy`, issue 81). Reads the copies back, so it puts them in normal memory unless `TLG_SLOT_RING_VRAM` says otherwise. Live: `/test_delay?slot_check=0/1`. |
| `TLG_SLOT_RING_VRAM` | `0` = off (default on; off with `TLG_SLOT_RING_CHECK=1`) | debug | Those copies lie in the frame ring in graphics memory and a draw binds them directly (issue 81); 0 = in normal memory, and every draw copies them once more. Live: `/test_delay?slot_vram=0/1`. |
| `TLG_STAGING_LOG` | value starting with `1` = on (default off; old renderer only) | debug | Logs the values the CPU reads from the 16x16 R32F staging texture, as a reference for the new renderer's readback. |
| `TLG_STATIC_ROWS` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_TEXSET_BY_ID` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_TEXTURE_AT_CREATION` | `1` = shadow, `2` = on, other = off (default 2) | debug | With 2, a texture enters the engine object table when it is created. With 0, it enters only at its first view (the old path). Only used with the native GPU layer. |
| `TLG_TEXTURE_VERSION` | value starting with `1` = shadow (default off) | debug | Tracks an engine texture's CPU content by its id, as a shadow check only. The "real" mode is not built. |
| `TLG_TSHARP_WATCH` | value starting with `1` = on (default off) | debug | Sets a hardware write watch on the texture descriptor that a 1920x1088 texture view keeps, to find the code that changes it. |
| `TLG_TWICE_TAIL` | any value (default unset) | debug | Only shown in the legacy switch report. It has no effect in this build. |
| `TLG_TYPED_BUFFERS` | `0` = off, `1` = shadow, `2` = on (default 2) | debug | Takes a bound buffer's address and size from the engine's objects instead of decoding its descriptor. With 0, every descriptor is decoded. |
| `TLG_UNREGISTER_ON_DELETE` | `0` = off (default on) | debug | When the engine deletes a buffer, removes it from our resource tables and registry. Counts show in /stats as unregister_at_delete. |
| `TLG_VERSION_CENSUS` | value starting with `1` = on (default off) | debug | Logs engine memory change events for a version census, the same as `TLG_REUSE_CENSUS`. Nothing else uses them. |
| `TLG_VKB_A18_GNF_STAGING` | value starting with `1` = on (default off) | test | Passes a texture file the engine loads (GNF) on whole, so a texture can take its data from that file. |
| `TLG_VKB_A18_NO_GUEST` | level `0`-`9` (default 7) | test | Moves the engine's GPU allocations into the new engine's own memory: 1 = 2D file textures, 2 = also arrays and cubes, 3 = 3D, 4 = render and depth targets, 5 = empty fixed buffers, 6 = everything else, 7 = every allocation. At 7 or more, the game's memory pool shrinks by 3808 MB (minimum 2560 MB). |
| `TLG_VKB_CB_IN_PLACE` | value starting with `1` = on (default off) | test | The GPU reads the engine's per-object constant buffer pool in place instead of copying it at each draw. |
| `TLG_VKB_CHANGED_MIN` | bytes (default 1048576 = 1 MiB) | test | Smallest buffer size that gets changed-page copies. |
| `TLG_VKB_CHANGED_PAGES` | `0` = whole copies (default on) | test | A big buffer mapped every frame is copied only where its bytes changed. |
| `TLG_VKB_DEVICE_BUFFERS` | `0` = off, `1` = check only, `2` = on (default 2) | test | Engine buffers the CPU cannot write get GPU copies. With 1 they are only hashed and watched. With 0 every buffer is read in place. |
| `TLG_VKB_DIRTY_PAGES` | value starting with `1` = on (default off; Windows only) | test | Copies a mapped buffer page by page, tracking which pages the CPU wrote. |
| `TLG_VKB_DYNAMIC_DEVICE` | `0` = in place (default on) | test | The engine's dynamic buffers become our own GPU buffers, copied when the engine unmaps them. |
| `TLG_VKB_DYN_CHECK` | value starting with `1` = on (default off) | debug | Hashes an in-place buffer when it is unmapped and at the next map, to find CPU writes without a map. |
| `TLG_VKB_FIRST_BIND_RECORDER` | `0` = old way (default on) | debug | A first bind found on the recording thread makes its GPU copy in the command stream. |
| `TLG_VKB_GPU_POOL` | `1` = force, `0` = off (default auto) | test | Linux only. Makes the game's memory pool GPU memory that the CPU maps. Auto turns it on only when the driver cannot use shared memory in place. |
| `TLG_VKB_GPU_POOL_WHOLE` | value starting with `1` = on (default off) | test | Makes all game memory one GPU block (the old way). By default only memory the game maps for the GPU becomes GPU memory. |
| `TLG_VKB_GPU_READ_TRAP` | `1` = buffers, `2` = also textures (default off) | debug | Catches every CPU access to memory the GPU writes. Slow. |
| `TLG_VKB_GPU_READ_TRAP_FILE` | file path (default vkb_gpu_read_trap.json in the log folder) | debug | Where the read trap report is written, every 5 seconds. |
| `TLG_VKB_HOST_CACHE` | value starting with `1` = on (default off) | test | Kill experiment: a 2 GiB GPU area caches in-place buffers at first use, so data goes stale. |
| `TLG_VKB_HOST_SCRATCH` | value starting with `1` = on (default off) | test | Kill experiment: a 256 MiB zeroed buffer stands in for in-place buffers. The picture is wrong. |
| `TLG_VKB_MAP_CENSUS` | value starting with `1` = on (default off) | debug | Logs each buffer map the engine makes: its use, map type, whether the pointer is the buffer's own memory, and the bytes. |
| `TLG_VKB_MEMO_BY_MEMORY` | `0` = old way (default on) | debug | A remembered buffer lookup only counts for the memory it was made for, so a buffer whose memory moved is looked up again. |
| `TLG_VKB_MOVE_CENSUS` | value starting with `1` = on (default off) | debug | Counts texture and buffer moves by the engine's heap mover that happen while a worker pass is open, and draws that may read a moved image too early. |
| `TLG_VKB_NO_HEAP_MOVER` | value starting with `1` = on (default off) | test | The PS4 heap mover never moves textures, so material setup never waits on it. |
| `TLG_VKB_NO_WATCH` | value starting with `1` = no watch, other values = watch (default no watch when copies are made at first bind and the check mode is off) | test | Stops watching buffers that have a GPU copy for changes. A watched buffer that changes goes back to in place for good. |
| `TLG_VKB_R3D_BARRIER_AFTER` | value starting with `1` = on (default off) | test | Adds a full memory barrier after each first-bind buffer copy. |
| `TLG_VKB_R3D_CHECK` | value starting with `1` = on (default off) | debug | Hashes each buffer copied at its first bind and watches it; an engine CPU write after the copy is logged and the buffer goes back to being read in place. |
| `TLG_VKB_R3D_DUMP` | value starting with `1` = on (default off; with `TLG_VKB_R3D_TRACE`) | debug | Dumps the host bytes and the GPU copy of buffers of the traced size, around the first-bind copy and at a few compute binds. |
| `TLG_VKB_R3D_FIRST_IN_PLACE` | value starting with `1` = on (default off) | test | The bind that makes a first-bind copy still reads the engine's memory in place; the copy is used from two submits later. |
| `TLG_VKB_R3D_LOG` | file path (default unset = off) | debug | Writes one line per first-bind buffer copy (submit, address, bytes, usage, bind, CPU access) to that file. |
| `TLG_VKB_R3D_SKIP` | comma list of buffer sizes in bytes (default empty) | debug | Buffers of those sizes never get a first-bind copy; they settle by hash instead. |
| `TLG_VKB_R3D_STALE_CHECK` | graphics submit number, 0 = off (default 0) | debug | At the census trigger, reads back every static buffer copied at or after that submit and logs any that differ from the engine's memory. |
| `TLG_VKB_R3D_TRACE` | buffer size in bytes, 0 = off (default 0) | debug | Logs every write that reaches a watched buffer of that size (our GPU copy, an UpdateSubresource) with its state and submit. |
| `TLG_VKB_R3D_VIA_BATCH` | `1` = copy in the upload batch, read in place until ready; `2` = copy in the upload batch, bound at once (default off) | test | Puts the first-bind buffer copy into the upload batch instead of the frame stream. |
| `TLG_VKB_R7_NO_CB_COPY` | value starting with `1` = on (default off) | debug | Constant buffers outside the frame ring are bound in place again instead of copied at the draw (note 56 bisect). |
| `TLG_VKB_RB_VERIFY` | list of codes: `sr` (staging readback reader), `fur` (fur results) (default empty = off) | debug | For each named readback, our code runs after the engine's into a dry sink and the results are compared. |
| `TLG_VKB_RING_PLACED` | `0` = off (default on; Linux only, needs VK_EXT_map_memory_placed) | debug | Maps the frame ring's GPU memory at an address below 40 bits that we choose; `0` = the driver's own address. |
| `TLG_VKB_RING_VRAM` | `0` = off (default on) | debug | Moves the engine's frame allocator ring into device-local, CPU-visible memory so the GPU reads it directly; `0` = read in place over the bus. |
| `TLG_VKB_SOURCE_CENSUS` | value starting with `1` = on (default off) | debug | Census of where buffers bound in place live (static, dynamic, staging, frame ring, other), with binds and bytes per kind. |
| `TLG_VKB_STAGE` | `0` = off (default on) | debug | Engine buffer data the GPU reads is staged (copied) per submission; `0` = read in place over the bus. |
| `TLG_VKB_STAGE_MERGE` | `0` = off (default on) | debug | A staged read reuses this submission's copy of the memory around it (issue 111); `0` = reuse only an exact same-range copy. |
| `TLG_VKB_STATIC_AT_BIND` | `0` = off (default on) | debug | A static engine buffer gets its GPU copy at its first bind; `0` = settle by hash and watch (the old way). |
| `TLG_VKB_TEST_SKIP_CPU_UPLOADS` | value starting with `1` = on (default off) | test | Kill experiment (wrong picture): drops the GPU copies of CPU-written buffer data. |
| `TLG_VKB_TEST_SKIP_HOST_FILLS` | value starting with `1` = on (default off) | test | Kill experiment: drops pattern fills into host memory (picture may be wrong). |
| `TLG_VKB_TEST_TICK_COPY_MB` | MB, 0 = off (default 0) | test | Copies that many MB inside a device buffer once a tick, to measure what a per-tick copy would cost (nothing reads it). |
| `TLG_VKB_TEXTURE_PACK` | `0` = off (default on) | debug | The new engine swaps in texture pack pictures; `0` = no swap and the menu row is greyed. |
| `TLG_VKB_UPLOAD_CENSUS` | value starting with `1` = on (default off) | debug | Counts CPU-written bytes by engine buffer and by caller (Unmap, UpdateSubresource, other); shown in `/stats`. |
| `TLG_VKB_VOLUME_FILE_READ` | `0` = off (default on) | debug | A 3D texture the GPU writes (light grid) gets its contents when the game finished reading its file. Off: it keeps its first copy, which can be made before the file is in (false colours of the room light, issue 193). |
| `TLG_VKB_VOLUME_READ_DELAY_MS` | milliseconds (default 0) | debug | Waits before the file of a texture that keeps its memory (light grids) is read, as a slow disk would: shows a first copy that was made too early. |
| `TLG_VKB_VOLUME_FIRST_COPY` | `0` = off (default on) | debug | Each 3D texture the GPU writes (light grids, fog volumes) gets one copy of the engine's memory as soon as it is readable, so the light grids are not left empty (teal light in s10_Pit). |
| `TLG_VKB_WATCH_VOLUMES` | value starting with `1` = on (default off) | debug | Arms a hardware write watch on the first probe volume textures to find the engine code that fills them; hits go to the log. |
| `TLG_VKB_WRITE_WINDOWS` | value starting with `1` = on (default off) | test | A written buffer binding with a proven write window is tracked by that range only, not the whole binding. |
| `TLG_WIDE_PAST_END` | any value (default unset) | debug | Only listed in the old-path switch report in `/stats`; no code acts on it in this build. |
| `TLG_WIDE_ROWS` | any value (default unset) | debug | Only listed in the old-path switch report in `/stats`; no code acts on it in this build. |
| `TLG_WRITTEN_NO_IMAGE` | `0` = off (old path), `1` = shadow, `2` = on (default 2) | debug | A written buffer binding with no live image in it skips the texture cache walk (one in 64 still walked as a check); `0` walks every time. |
| `TLG_WRITTEN_ROWS` | any value (default unset) | debug | Only listed in the old-path switch report in `/stats`; no code acts on it in this build. |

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
| `TLG_CARD` | DRM card name such as `card1` (default: the first card with GTT memory counters) | test | Which card the memory sampler `tools/vkb-sweep/memsample.sh` reads. |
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
| `TLG_SHADER_BUILD_STATS` | `1` = on; unset/other = off (stats also on with shader_prebuild). Arico Engine: on unless `0` (a line per shader built while playing and the 5-second summary); `1` adds the per-frame and cache-use lines | test | Logs a line per shader the game had to translate itself and per cache lookup, to grow and check the shader list. |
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
| `TLG_VKB_STORED_SHADOW_RESIZE` | `0` = off; unset/other = on (default on) | test | New engine (`TLG_VKB=1`): drops a stored far shadow made at another shadow size (shadow_scale 0/2) so the game draws it again at the current size; 0 = old behaviour (far shadow missing, scene too bright). Each drop is counted (`/native` scene_cull `shadow_map.stored_shadow_redraws`) and logged at info level when the stored one is 2048 (the level's stored far shadows were 2048 at every shadow size setting on AMD Linux, issue 373); another stored size stays a warning (`stored_shadow_not_2048`). |
| `TLG_WARN_META_TEXTURE` | any value = on (even `0`); unset = off | debug | Logs a warning when a shader samples a texture address that is GPU metadata (costs a hash lookup per texture per draw). |
| `TLG_WAVE64_STAGES` | `1` = on; unset/other = off | player | Requests 64-wide subgroups only for stages the driver lists as supporting it (fixes a validation error on RDNA2/3, PR #173); launcher Debug > Flags sets 1. |
| `TLG_XESS` | `0` = off; unset/other = on (needs libxess.dll, Windows) | debug | 0 never loads XeSS, so it is reported unavailable. |
| `TLG_AABB_TABLE_LOCK` | `0` = off (default on) | debug | The bounding-box checks read the engine's group table under the engine's own lock (100 ms limit); `0` reads it without the lock, the old way. |
| `TLG_ASC_EARLY_FENCE` | `0` = off (default on) | debug | Lets the fence of copy-only async compute work signal at parse time. Needs `TLG_FREE_HOLD` on. |
| `TLG_ASC_QUEUE` | `0` = off (default on) | debug | Runs async compute queue 1 on a second queue of the graphics family; a family with only one queue falls back to one queue. |
| `TLG_AUDITS` | `0` = off (default on) | debug | The "1 in 64 takes the old path and is compared" audits of every real mode. Turn off for measuring runs and releases. |
| `TLG_BARRIER_GUARD` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_CAMERA_OFF` | comma list: `manager`, `after`, `physics`, `bridge`, `sensors` (default none) | debug | Gives these camera and AI parts back to the engine. |
| `TLG_CAPTURE_TEST` | seconds N (default 0 = off) | test | Self test: takes a screenshot and a video N seconds after the first frame. |
| `TLG_CAPTURE_TEST_SECONDS` | seconds (default 5) | test | Length of the capture self-test video. |
| `TLG_COMPACT_TAKE` | `0` off, `1` shadow, `2` real (default 2) | debug | A draw the hook planned is taken as a compact command (header, user data and ids) instead of a full record copy. |
| `TLG_COMPUTE_CONST_RING` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_CONST_OFFSET_FLOATRULE` | `0` = off (default on) | debug | Under the constant-offset layout every load element size gets its own offset; `0` keeps the old rule. Part of the shader cache's translator key. |
| `TLG_COUNTER_RING` | any value except empty or `0` = on (default off) | debug | Samples counters at every present into `user/log/counter_ring.csv` (marks in `counter_ring_marks.txt`). |
| `TLG_COUNTER_SNAPSHOT` | `0` = off (default on) | debug | Every 20 s the debug server writes its reports to `user/log/last_counters.json`. |
| `TLG_COVERAGE_CENSUS` | exactly `1` = on (default off) | debug | Counts, per operation, whether every binding has a native path. |
| `TLG_CROSS_WAIT` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_DARK_FRAMES` | `1` = on (default off) | debug | Dark-frame monitor: shrinks each frame to 256x144 and logs any frame clearly darker than both neighbours. |
| `TLG_DEBUG_SERVER_PORT` | port, `0` = off (default off; the launcher sets 7777 when the new engine is on, the sweep 8790) | debug | Port of the local debug server on 127.0.0.1 (`/status`, `/stats` and more). |
| `TLG_DECAL_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the decal pass loop instead of the engine's. |
| `TLG_DISPATCH_EXECUTOR` | `0` off, `1` shadow, `2` real (default 2) | debug | Dispatch buffer bindings come from the executor's native sources; `0` sends every binding through the old path. |
| `TLG_DISPATCH_SPLIT` | exactly `1` = on (default off) | debug | Timing census of dispatches (counters only). |
| `TLG_DISPATCH_SPLIT_EVERY` | N ≥ 1 (default 8) | debug | One dispatch or draw in N is timed by the split censuses. |
| `TLG_DRAIN_AUDIT` | on/off (default off) | debug | Records queued-write ranges and the planner's guest reads; report at `/drain`. |
| `TLG_DRAIN_LAZY` | `0` = off (default on) | debug | Waits only at reads that touch a pending queued write; `0` brings back the full wait before every planning. |
| `TLG_DRAW_EXECUTOR` | `0` off, `1` shadow, `2` real (default 2) | debug | Like `TLG_DISPATCH_EXECUTOR`, for draws. |
| `TLG_DRAW_SPLIT` | `1` = on (default off) | debug | Timing census of draws by draw class, plus the index bind steps. |
| `TLG_E5_TAGS` | `0` = off (default on) | debug | `0` leaves occlusion-query and CP DMA packets raw, as before E5. |
| `TLG_EFFECTS_OFF` | comma list of parts such as `wind`, `area`, `color` (default none) | debug | Gives these effect and environment tasks back to the engine. |
| `TLG_EPOCH_PLANNER` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_EXTRA_FRAMES` | N (default 0) | test | Decoupling prototype: renders and presents up to N extra frames of the last game tick while no new frame is posted. Also set via `/test_delay`. |
| `TLG_EXTRA_FRAMES_OBJECTS` | `0`, `1`, `2` (default 0) | test | `1` rebuilds the objects' constant blocks from the extra frame's camera; `2` also moves each model matrix forward. |
| `TLG_EXTRA_FRAMES_S10` | `1` = on (default off) | test | The extra frames also run the S10 particle step. |
| `TLG_EXTRA_FRAMES_STILL` | `0`, `1`, `2` (default 0) | test | `1` makes the extra frames repeat the tick's camera (no extrapolation); `2` restores the view right after capture (the old order). |
| `TLG_FIF_GAME_WAIT` | `0` off, `1` until the frame's end-of-pipe interrupt, `2` until the raster thread ran the frame (default: on at frames-in-flight 0, else off) | test | The game thread waits for its own frame. |
| `TLG_FIF_PRESENTER_WAIT` | `0` \| `1` (default: on at frames-in-flight 0, else off) | test | The presenter waits for the frame it just made. |
| `TLG_FLIGHT` | `0` = off (default on) | debug | Per-thread flight recorder, read by `/flight`, the crash report and the glitch marker. |
| `TLG_FORWARD_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the forward pass loop instead of the engine's. |
| `TLG_FRAMES_IN_FLIGHT` | `0` = the game waits for its own frame, `1` = one frame in flight (default 0 or the frames.json value; the launcher sets 1) | player | Overrides `user/custom_configs/<serial>.frames.json`. |
| `TLG_FRAMEWALK` | `0` = off (default on) | debug | F5 freezes the frame and enables the recording keys (Shift+F5 = debugger mode). |
| `TLG_FRAMEWALK_CAPTURE` | `0` = off (default on) | debug | In debugger mode, F5 captures one whole frame before freezing; `0` freezes at once. |
| `TLG_FRAME_OFF` | `jobs` (default none) | debug | Gives the frame's four job calls back to the engine. |
| `TLG_FRONT_DECIDE` | `0` off, `1` shadow, `2` real (default 0) | debug | The front end decides each buffer binding's ring copy and engine record for the executor. |
| `TLG_GAME_TIME` | `0` = off (default on) | debug | Environment animation uses the engine clock's raw frame time, so it keeps moving while the game is paused, as on console. |
| `TLG_GBUFFER_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the G-buffer pass loop instead of the engine's. |
| `TLG_GEN_CENSUS` | any value except empty or `0` = on (default off) | debug | Census of generator draws (tag phases, merge census, input table audit); also turns on the site census. |
| `TLG_GEN_NATIVE_LEAF` | level number (default 0) | debug | ≥2 native forward prologue, ≥4 native per-primitive resource set, 5 also instance-group bind and special token. |
| `TLG_GLITCH_AUTO` | `1` = on (default off) | debug | Automatic glitch detector: saves an odd frame and its neighbours as PNG in `user/log/glitch_auto`. |
| `TLG_GLITCH_AUTO_THRESHOLD` | score (default 15) | debug | Score above which the glitch detector saves frames. |
| `TLG_HOOK_DIFF` | `0` off, `1` shadow, `2` real (default 2) | debug | A draw whose fixed-state key matches the previous draw reuses that state without a lock; `0` looks up every state under the lock. |
| `TLG_HOOK_OWNED` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_HOOK_OWNED_RECORDING` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_HOOK_PLAN` | `0` off, `1` shadow, `2` real (default 0) | debug | The hook makes the draw plan at record time. |
| `TLG_HOOK_PROF` | any value except empty or `0` = on (default off) | debug | Every hook handler runs inside a profiler probe named `hook.<name>`. |
| `TLG_HOOK_RING` | any (default unset) | debug | Only shown in the debug server's legacy report; has no effect in this build. |
| `TLG_INST_CLAIM` | `0` = off (default on) | debug | The render side claims the instance-refresh mark atomically before the rebuild, so late changes are not lost. |
| `TLG_INST_GEN` | `0` = off (default on under the new engine) | debug | Our code runs the GPU instancing loop instead of the engine's. |
| `TLG_JOB_GEN` | `0` = off (default on) | debug | The scene's small async jobs are issued by our code. |
| `TLG_JOB_MIN_US` | µs (default 8) | debug | Frame-profiler jobs shorter than this are not written. |
| `TLG_L6_TIMERS` | `1` = on (default off) | debug | Measures the wall time of the hook's parts. |
| `TLG_LEGACY_AI_CONTROLLER` | `1` = on (default off) | debug | Gives the AI controller tasks back to the engine. |
| `TLG_LEGACY_AI_PREPARE` | `1` = on (default off) | debug | Gives the Ai2 prepare step back to the engine. |
| `TLG_LEGACY_ANIM_QUERY_WAIT` | `1` = on (default off) | debug | K2 fix A: the query recording waits for the soldiers' animation jobs instead of the lock list. Ignored when `TLG_VKB_QUERY_CARRY=1`. |
| `TLG_LEGACY_DEPTH_BIAS` | `1` = on (default off) | debug | Applies the depth bias fields of the rasterizer description. |
| `TLG_LEGACY_ENGINE_AI` | value starting with `1` = on (default off) | debug | Gives all AI, input and camera tasks (A14) back to the engine. |
| `TLG_LEGACY_ENGINE_ANIMATION` | value starting with `1` = on (default off) | debug | Gives the game's animation tick back to the engine. |
| `TLG_LEGACY_ENGINE_BEGIN_RECORDING` | value starting with `1` = on (default off) | debug | Gives the render device's BeginRecording back to the engine. |
| `TLG_LEGACY_ENGINE_CALL_ARGS` | value starting with `1` = on (default off) | debug | Calls the animation key blends and a particle matrix function without all their arguments, as before 2026-12-03 (issue 188). |
| `TLG_LEGACY_ENGINE_CAMERA` | value starting with `1` = on (default off) | debug | Gives the camera and AI parts (manager, after step, physics, bridge, sensors) back to the engine. |
| `TLG_LEGACY_ENGINE_EFFECTS` | value starting with `1` = on (default off) | debug | Gives the effects and environment tasks back to the engine. |
| `TLG_LEGACY_ENGINE_FRAME` | value starting with `1` = on (default off) | debug | Gives the game's frame structure (main loop, task graph, job system) back to the engine. |
| `TLG_LEGACY_ENGINE_FRAME_START` | value starting with `1` = on (default off) | debug | Gives the render device's start-of-frame resource rotation back to the engine. |
| `TLG_LEGACY_ENGINE_PARTICLES` | value starting with `1` = on (default off) | debug | Gives the particle tasks back to the engine. |
| `TLG_LEGACY_ENGINE_PASS_LOOPS` | value starting with `1` = on (default off) | debug | Gives the forward, decal, skinning, wet and instancing loops and the Z views back to the engine; each `TLG_*_GEN` still wins when set. |
| `TLG_LEGACY_ENGINE_POST_EFFECTS` | value starting with `1` = on (default off) | debug | Gives the post effects back to the engine. |
| `TLG_LEGACY_ENGINE_POST_SETUP` | exactly `1` = all; comma list such as `smaa,tile` = those parts (default none) | debug | Gives the post-effect setups back to the engine. |
| `TLG_LEGACY_ENGINE_RENDER_FRAME` | value starting with `1` = on (default off) | debug | Gives every section of the render device's RenderFrame back to the engine. |
| `TLG_LEGACY_ENGINE_RENDER_SCENE` | value starting with `1` = on (default off) | debug | Gives every section of the render device's RenderScene back to the engine. |
| `TLG_LEGACY_ENGINE_SCENE_LOOPS` | value starting with `1` = on (default off) | debug | Gives the RenderScene loops (async jobs, scene passes, begin-recording, vertex cluster and emitter loops) back to the engine; each generator's own switch still wins. |
| `TLG_LEGACY_ENGINE_SCENE_PREP` | value starting with `1` = on (default off) | debug | Gives the scene's per-frame preparation tasks back to the engine. |
| `TLG_LEGACY_ENGINE_SPATIAL` | value starting with `1` = on (default off) | debug | Gives the spatial queries and navigation back to the engine. |
| `TLG_LEGACY_ENGINE_SYSTEMS` | value starting with `1` = on (default off) | debug | Gives the game systems and UI tasks back to the engine. |
| `TLG_LEGACY_ENGINE_WORLD` | value starting with `1` = on (default off) | debug | Gives the game world's per-frame tasks back to the engine. |
| `TLG_LEGACY_LABEL_UNITS` | value starting with `1` = on (default off) | debug | Lets an older compute submit unit's end records write a shared label after a newer unit; by default only the newest unit writes it. |
| `TLG_LEGACY_PASS_LOOPS` | value starting with `1` = on (default off) | debug | Gives all of the engine's draw-pass loops that our code took over (forward, decal, skinning and more) back to the engine's own code. |
| `TLG_LEGACY_PHYSICS` | value starting with `1` = on (default off) | debug | Gives all of the game's physics steps that our code took over (rigid-body watch, update, ragdolls, delayed post-physics tasks, Trico's physics) back to the engine. |
| `TLG_LEGACY_QUERY_CUT` | value starting with `1` = on (default off) | debug | Old path: an occlusion query is ended at an engine submit inside it, instead of carried on into the next submission. |
| `TLG_LEGACY_READER_TABLE` | value starting with `1` = on (default off) | debug | The staging read-back reader finds each result's group in the group table as it is at the read (the engine's way, issue 295 crash); by default it uses the table as it was at the recording that made the results. |
| `TLG_LEGACY_READS_AT_DELETED` | value starting with `1` = on (default off) | debug | Old path: a texture the game deleted still takes file reads into its old memory until its entry is removed in drawing order (gave the rare error line `a18_upload_unmatched`, issue 261). |
| `TLG_LEGACY_RENDER_SCENE_STAGES` | list of RenderScene stage names, `,` or `;` between (default unset) | debug | Gives the named RenderScene stage handlers (e.g. `CascadeShadows,LightRecords`) back to the engine, to bisect one stage. |
| `TLG_LEGACY_SCENE_CULL` | value starting with `1` = on (default off) | debug | Gives the frame's scene culling (SceneCull task) back to the engine's own code. |
| `TLG_LEGACY_SCENE_DRAW` | value starting with `1` = on (default off) | debug | Gives the scene-to-frame snapshot (SceneDraw task) back to the engine's own code. |
| `TLG_LEGACY_SCENE_PREPARE` | value starting with `1` = on (default off) | debug | Gives PrepareScene and GatherSceneOnly (frame upkeep, 2D overlay geometry, scene object lists) back to the engine's own code. |
| `TLG_LEGACY_SHARED_BUFFER_BLOCKS` | `1` = on (default off) | legacy | Makes the engine's device buffers and device copies in the allocator's shared blocks again, as before work issue 326 (default: a pool of their own, so blocks freed at a stage change go back). |
| `TLG_LEGACY_TRICO_PHYSICS` | value starting with `1` = on (default off) | debug | Gives Trico's physics tasks back to the engine's own code (TLG_LEGACY_PHYSICS=1 does this too). |
| `TLG_LEGACY_VIEW_IDENTITY` | value starting with `1` = on (default off) | debug | Old path: every image view uses the identity channel mapping instead of the channel selects the texture asks for. |
| `TLG_LEGACY_VKB_BARRIERS` | value starting with `1` = on (default off) | debug | Old barrier rule in the new renderer: a full barrier before every command except draws and at every pass change, instead of only where memory overlaps. |
| `TLG_LEGACY_WORKER_WAITRENDER` | value starting with `1` = on (default off) | debug | Old path: engine worker 1 waits for the render thread before every job (a PS4 core share); by default the wait returns at once. |
| `TLG_MARKER` | value starting with `0` = off (default on) | debug | The glitch marker: F6 (full) or F7 (light) writes a `user/log/glitch_<n>_<time>/` folder with recent draws, counters and the frame; 0 turns the keys and the draw table off. |
| `TLG_NATIVE_DEVICE` | value starting with `0` = off (default on) | debug | The table of every engine device object (buffers, textures, views) by its engine id, filled from the creation hooks; 0 turns the table off. |
| `TLG_NATIVE_HANDLES` | 0 = off, 1 = by id, 2 = by id and compared with the address lookup (default 2) | debug | Finds a draw's immutable engine buffers by the engine's id instead of by address; 2 also checks each against the address lookup (the lookup wins). |
| `TLG_NATIVE_LIST` | value starting with `0` = off (default on) | debug | Reuses a stored package of a draw record's state half (targets, fixed state, programs) per engine state key instead of building it again. |
| `TLG_NDD` | 0 = off, 1 = shadow (build and compare), 2 = native draw for published keys (default 0) | debug | Native draw description: builds a draw's description from the engine's objects before the old hook runs; 2 draws known keys natively. |
| `TLG_OWNERSHIP_EARLY_IRQ` | unset, empty or starting with `0` = off; any other value = on (default off) | debug | With the ownership gate: a frame's end-of-pipe interrupt fires when the raster thread reaches the frame end, not when the GPU is done; refused without TLG_OWNERSHIP_GATE. |
| `TLG_OWNERSHIP_GATE` | unset, empty or starting with `0` = off; any other value = on (default off) | debug | The game's frame slot wait counts frames the raster thread has not reached instead of frames the GPU has not finished; needs frame depth 2. |
| `TLG_PARTICLES_OFF` | list of part names: effectnode, genproc, steprange, tricogen, tricoprepare, tricoproc, tricostep (default none) | debug | Gives the named particle tasks back to the engine's own code, one part at a time (name match inside the text). |
| `TLG_PASS_CENSUS` | value starting with `1` = on (default off) | debug | Counters only: per depth-only draw and compute dispatch, the distinct state groups and kernel runs; published as `pass_census`. |
| `TLG_PASS_LOOPS_OFF` | comma list of pass loop names, e.g. `skybox,spare_target` (default none) | debug | Gives the named draw-pass loops back to the engine's own code, one at a time. |
| `TLG_PASS_LOOPS_VERIFY` | comma list of pass loop names (default none) | debug | Runs the engine's version of each named pass loop, then ours dry from the same state, and compares the draws and calls. |
| `TLG_PHYSICS_OFF` | comma list: snoop, update, end, phases, character, ragdoll, solver_pre, solver_post, snoop_tick, character_pre, begin, delay, delay_gather, delay_frame, delay_collect, delay_anim, delay_proxy (default none) | debug | Gives the named physics parts back to the engine's own code, one at a time. |
| `TLG_PHYSICS_VERIFY` | comma list, e.g. `snoop`, `delay_gather` (default none) | debug | Runs the engine's version of the named physics part and checks ours against it. |
| `TLG_PLANNER_CENSUS` | value starting with `1` = on (default off) | debug | Counters only: times the barrier planner's steps and flushes on one access in 8; published inside `dispatch_split` as `planner`. |
| `TLG_PLANNER_SPIN_US` | microseconds (default 50) | debug | How long the planner thread spins waiting for the next plan request before it sleeps (only with TLG_PLANNER_THREAD=1). |
| `TLG_PLANNER_THREAD` | value starting with `1` = on (default off) | debug | A separate planner thread makes the hook's draw plans instead of the game's thread (correct but measured slower). |
| `TLG_PLAN_POINTERS` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | A draw plan points at the cached fixed state instead of copying it (about 1 KB); 1 copies and checks a pointer would have matched. |
| `TLG_POST_SETUP_TRACE` | value starting with `1` = on (default off) | debug | Logs every render API call inside the SMAA and tile post-effect setups ("setup-trace" lines), to compare the engine's run with ours. |
| `TLG_PROF_GROUPS` | comma list of probe group names (default: every group) | debug | Which probe groups the Shift+F9 profiler capture records. |
| `TLG_PROF_LEVEL` | 1..9 (default 2) | debug | Probe detail level of the Shift+F9 profiler capture; higher records finer probes. |
| `TLG_PROF_SECONDS` | seconds, 1..60 (default 10) | debug | Length of the Shift+F9 profiler capture. |
| `TLG_PROF_THREADS` | comma list of thread name parts, or `all` (default: the raster thread; with the new renderer its render, present and vkb threads) | debug | Which threads the Shift+F9 profiler capture records. |
| `TLG_PROGRESS_WAITS` | value starting with `0` = off (default on) | debug | The frame gate's wait has no time limit while frame counters still move; it gives up only after 10 s without progress. |
| `TLG_PUBLISHED_PLAN` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_PUBLISH_OBJECT_IDS` | value starting with `1` = on (default off; also /test_delay?publish_ids=1) | test | Fills the object id buffers from ids computed at SceneDraw for that frame, not from the engine object list already rebuilt for the next tick. |
| `TLG_PURE_PLAN` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_RARE_EVENT_TEST` | set to any value = on, even `0`; a positive number = seconds, else 3 (default off) | debug | Makes up one rare event and open item after that many seconds, to check the rare_events.txt file and the snapshot. |
| `TLG_REGISTRY` | value starting with `1` = on (default off) | debug | Shadow resource registry: every engine object a draw binds is entered by its id, for the backend's audit; nothing in rendering depends on it. |
| `TLG_RENDERDOC` | value starting with `1` = on (default off) | debug | Loads RenderDoc from TLG_RENDERDOC_DIR before Vulkan starts and enables its layer for this process only, for frame captures (/renderdoc?capture=1). |
| `TLG_RENDERDOC_AT` | present number, or a comma list (default unset) | debug | With TLG_RENDERDOC=1: captures the frame after each listed present. |
| `TLG_RENDERDOC_DIR` | folder path of a portable RenderDoc (default unset) | debug | Where TLG_RENDERDOC=1 loads RenderDoc from; without it RenderDoc is not loaded. |
| `TLG_RENDERDOC_TAG` | name (default `tlg`) | debug | File name prefix of RenderDoc captures: `user/log/rdc/<name>_frameX.rdc`. |
| `TLG_RENDER_FRAME_OFF` | list of part names: dyntex, targets, labels (default none) | debug | Gives the named RenderFrame sections (dynamic textures, first-frame targets, graphics-to-async labels) back to the engine's own code. |
| `TLG_REUSE_CENSUS` | value starting with `1` = on (default off) | debug | Records the renderer's identity events (buffers created, placed, images registered) with their memory ranges, as TLG_VERSION_CENSUS does; nothing else reads them in this build. |
| `TLG_SCENE_CULL_OFF` | list of part names: task, body, init, planes, spawn, inline, sort, volume, settings, skin, cascades (default none) | debug | Gives the named scene culling parts back to the engine's own code (name match inside the text). |
| `TLG_SCENE_CULL_VERIFY` | list of part names: init, planes, spawn, volume, skin, cascades (default none) | debug | Runs the engine's version of each named culling helper on a copy and compares it with ours. |
| `TLG_SCENE_DRAW_OFF` | list of part names: task, body, views, batches, lights, prims (default none) | debug | Gives the named SceneDraw parts back to the engine's own code (name match inside the text). |
| `TLG_SCENE_DRAW_VERIFY` | list of part names: lights, views (default none) | debug | Runs the engine's version of the named SceneDraw records into a scratch copy and compares them byte by byte with ours. |
| `TLG_SCENE_PREPARE_OFF` | comma list: prepare, gather (default none) | debug | Gives PrepareScene (`prepare`) or GatherSceneOnly (`gather`) back to the engine's own code. |
| `TLG_SCENE_PREPARE_VERIFY` | comma list: geometry, gather (default none) | debug | Checks our overlay geometry or scene gather against the engine's. |
| `TLG_SITE_CENSUS` | `1` = on (default off; TLG_GEN_CENSUS=1 also turns it on) | debug | Counts the draws by the call site that made them (engine code or a generator, native or not); published in the draw site census. |
| `TLG_SITE_GEN` | value starting with `0` = off; any other value = on (default on, off with TLG_LEGACY_ENGINE_SCENE_LOOPS=1) | debug | The dispatch site generators: our code does the engine's steady-state loop tails and dispatches instead of the engine's code. |
| `TLG_SKIN_GEN` | value starting with `0` = off; any other value = on (default on, unless the engine scene loops are given back) | debug | Our generator runs the skinning loop instead of the engine's code. |
| `TLG_SKIP_USER_DATA` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | The hook skips a stage's descriptor user data when the record's binding list already covers that shader; 0 writes every stage's user data as before. |
| `TLG_SOUND_OFF` | list of part names: out, stream, loader, task (default none) | debug | Gives the named sound parts back to the engine's own code (name match inside the text). |
| `TLG_SPATIAL_OFF` | list of part names: after, before, navmesh, nearest, paths, points, tracking, update, volumes (default none) | debug | Gives the named spatial query and navigation parts back to the engine's own code. |
| `TLG_SPLIT_BIND` | number; `1` = on (default 0) | debug | Old renderer: the record-side work a draw's resolve half decides (uploads, copies) is queued and run by the record half, in order. |
| `TLG_SPLIT_CENSUS` | value starting with `1` = on (default off) | debug | Counters only: which shared caches each raster thread operation touches and for how long, to plan the thread split. |
| `TLG_SPLIT_QUEUE` | number of draws (default 64 with TLG_SPLIT_THREAD, else 0; needs TLG_SPLIT_BIND=1) | debug | How many draws may wait between the resolve half and the record half before they are recorded. |
| `TLG_SPLIT_THREAD` | value starting with `1` = on (default off; needs TLG_SPLIT_BIND=1) | debug | The record half runs on its own thread (`shadPS4:GpuRecord`) with a shared, bounded queue. |
| `TLG_STORAGE_TABLE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2; 0 when TLG_VIEW_TABLE is off) | debug | Storage (written) images are found through the view table by id; 0 = found by their T# words at every bind. |
| `TLG_SYSTEMS_OFF` | list of part names, e.g. animal, demo, fur, menu, overlay, subtitle, timer (default none) | debug | Gives the named game system and UI tasks back to the engine's own code (name match inside the text). |
| `TLG_TARGET_DESC` | value starting with `1` = on (default off) | debug | Shadow check: compares render and depth targets' console words with what the engine's objects say; counters in /stats. |
| `TLG_TARGET_DESC_USE` | value starting with `0` = off (default on) | debug | Render and depth target descriptions built from the engine's objects feed the draw instead of the register decode. |
| `TLG_TARGET_DESC_USE_VERIFY` | value starting with `1` = on (default off) | debug | Builds the target descriptions and checks them against the register decode, keeping the registers' result. |
| `TLG_TARGET_REGFREE` | value starting with `0` = off (default on) | debug | Register-only target fields (tile mode, compression, depth read-only bits, clear values) come from fixed values and the clear call, not the registers, unless a guard trips. |
| `TLG_TARGET_REGFREE_VERIFY` | value starting with `1` = on (default off) | debug | Computes the register-free target fields and compares them with the registers, keeping the registers' values. |
| `TLG_TARGET_REGONLY` | value starting with `1` = on (default off) | debug | Counters only: candidate values for register-only target fields are compared with the register decode, plus value histograms per field. |
| `TLG_TARGET_TABLE` | 0 = off, 1 = shadow, 2 = on; other values = 0 (default 2) | debug | Render and depth targets are found by the engine view id in the view table; 0 = found by their register words. |
| `TLG_TARGET_TAIL` | any (default unset) | debug | Only echoed in the `legacy` switch report; no code reads it in this build. |
| `TLG_TEST_DELAY_GPU_US` | microseconds (default 0 = off) | test | Sensitivity test: adds a serial GPU spin of that length once a frame (its rate measured by timestamps on the machine, at most 1 s a frame; /test_delay shows the real length under gpu_spin), to see if the GPU is on the critical path; changeable live via /test_delay. |
| `TLG_TEST_DELAY_PRESENT_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long on the presenter thread before each present; changeable live via /test_delay. |
| `TLG_TEST_DELAY_RECORD_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long once a frame on the recording thread of the frame's first graphics submit. |
| `TLG_TEST_DELAY_RENDER_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long once a frame on the engine's render thread (at the flip). |
| `TLG_TEST_DELAY_RESOLVER_US` | microseconds (default 0 = off) | test | Sensitivity test: busy-waits that long once a frame on the resolver thread (vkb:Recorder). |
| `TLG_TEST_DELAY_TASK` | `<name>@<us>[+<name>@<us>...]` (default unset) | test | Sensitivity test: busy-waits that long at the end of each run of the named engine task (needs a spans file). |
| `TLG_UI_TRACE` | value starting with `1` = on from the start (default off) | debug | Traces what the chosen UI pixel shaders read from game memory. It can also be started in-game with /uitrace. It writes uitrace.json. |
| `TLG_UI_TRACE_PS` | comma list of hex pixel shader hashes (default `bb4d66bf`) | debug | Picks which pixel shaders the UI trace follows. |
| `TLG_VIEW_TABLE` | `0` = off, `1` = shadow, `2` = on (default 2) | debug | Finds read-only image bindings by the engine's view id. With 0, each binding is found by its texture descriptor (the old path). |
| `TLG_ARICO_FALLBACK` | `1` = Classic Engine for this run, `0` = never switch (default unset) | internal | The game sets it to 1 and restarts, after asking the player, when the Arico Engine cannot run with the game's code (no hooks installed, #179). It wins over `TLG_VKB`. The player's renderer choice is not changed. |
| `TLG_VKB` | `1` = on, `0` = off (default off; the launcher sets it when the renderer is vulkan) | player | Turns on the Arico Engine. A value set outside the launcher wins. With it on, frames in flight default to 1. |
| `TLG_SHADOW_RATE` | `a,b,c,d` redraw rates per sun shadow layer, nearest first (unset = 1,2,3,3 when shadow timing is on) | test | Arico Engine only: sets other shadow timing rates and turns shadow timing on by itself; 1 = every frame. |
| `TLG_VKB_AA` | `fsr3` (or `1`), `fsr4`, `dlaa`, `taa`, `xess`, `auto`, `off` (or `0`) (default off; the launcher sets it) | player | Anti-aliasing at start. `auto` = DLAA if DLSS is installed, else FSR 4 on RDNA 4, else FSR 3.1. A choice that cannot run hands over to another one. |
| `TLG_VKB_AA_CENSUS` | value starting with `1` = on (default off) | debug | Counts draws per depth target (writes and tests) for the anti-aliasing work. |
| `TLG_VKB_AA_CHOICE` | `0` = old way (default on) | test | Read by the launcher and the engine. With 0, `taa` or unknown values mean AA off without a log line, and the launcher only passes dlss, fsr3 and fsr4. |
| `TLG_VKB_AA_JITTER` | `0` = off (default on) | debug | The camera jitter that anti-aliasing needs. |
| `TLG_VKB_AA_LEAN` | `0` = old rule (default on) | test | Lets batched (lean) draws run while anti-aliasing is on. The motion pass and SMAA stay on the normal path. |
| `TLG_VKB_AA_LIVE` | `0` = off (default on) | test | Lets the in-game Anti-aliasing row switch AA live. With 0, the row is greyed and DLSS only starts for `TLG_VKB_AA=dlaa`. |
| `TLG_VKB_AA_MESH_KEY` | `0` = old key (default on) | debug | Matches a jittered draw with its pre-pass by the mesh. The old key never matched. |
| `TLG_VKB_AA_OTHER_OFF` | value starting with `1` = on (default off) | test | A menu choice the engine has no AA for runs without AA instead of handing over to FSR 3.1. |
| `TLG_VKB_AA_PASS_FRAME` | `0` = old way (default on) | debug | Pass workers use a copy of the frame's jitter state. With 0 they share live state, which caused a crash. |
| `TLG_VKB_AA_SHARPNESS` | number `0`-`1` (default 0.5) | test | AA sharpness. Only used when the player's Sharpening setting does not apply; otherwise it is ignored with a log note. |
| `TLG_VKB_AI_CONTROLLER_VERIFY` | value starting with `1` = on (default off) | debug | Works out the AI controller step on a copy, runs the engine's version, and compares the two. |
| `TLG_VKB_AI_PREPARE_VERIFY` | value starting with `1` = on (default off) | debug | The engine runs the AI prepare step, and hooks compare our decisions on the same state. |
| `TLG_VKB_ALL_STATE` | value starting with `1` = on (default off) | debug | Sends all draw state on every draw instead of only what changed. |
| `TLG_VKB_ANIM_VERIFY` | text holding part names such as `prop`, `sort` (default none) | debug | Checks our animation player against the engine's in the same run. |
| `TLG_VKB_ANIM_WAIT_TIMES` | value starting with `1` = on (default off) | debug | Logs the animation wait in parts plus job run times, as averages every 600 waits. |
| `TLG_VKB_ASYNC_CENSUS` | value starting with `1` = on (default off) | debug | Logs async compute work next to graphics work, in recording order. |
| `TLG_VKB_ASYNC_CENSUS_FROM` | frame number (default 1600) | debug | The frame from which the async census logs 3 frames to log/vkb_async_census.txt. |
| `TLG_VKB_BARRIER_BY_SHADER` | value starting with `1` = on (default off) | debug | Per compute shader: commands checked, barriers made, and the first cause. |
| `TLG_VKB_BASE_VERTEX` | `0` = old way (default on) | debug | Handles vertex offsets the way the engine's shader expects. With 0, Vulkan always adds them. |
| `TLG_VKB_BATCH_MAX` | number of draws (default 128; `0` = cut only at the pass end) | test | Ends a draw batch after this many draws, so recording starts sooner. |
| `TLG_VKB_BIND_CENSUS` | value starting with `1` = on (default off) | debug | Counts buffer binds by kind: device copy or in place. |
| `TLG_VKB_BR_VERIFY` | text containing `b3` = on (default off) | debug | Checks our begin-recording bounding box dispatch list against the engine's. |
| `TLG_VKB_CAMERA_VERIFY` | comma list of `manager`, `after`, `physics`, `bridge`, `sensors`, or `all` (default off) | debug | Compares our camera tasks with the engine's. |
| `TLG_VKB_CAS` | `0` = off (default on) | test | CAS sharpening on the finished picture, from the menu's Sharpening rows. With 0 there is no CAS and the rows are greyed. |
| `TLG_VKB_CB_AT_DRAW` | value starting with `1` = on (default off) | test | Copies in-place constant buffers at the engine's draw call. Also turns off resolving on the recording thread. |
| `TLG_VKB_CB_CENSUS` | value starting with `1` = on (default off) | debug | Counts constant buffer copies whose bytes repeat within one submission. |
| `TLG_VKB_COMPUTE_DELAY_US` | microseconds (default 0) | test | Busy-waits before a compute submit's records run, to test whether they hold up the frame. |
| `TLG_VKB_CONTRACT` | value starting with `1` = on (default off) | test | Lets the driver fuse multiply-add in pixel and compute shaders. Changes the shader store's translator settings. |
| `TLG_VKB_CONTRACT_CENSUS` | value starting with `1` = on (default off) | debug | Counts how the engine uses the graphics API and checks GPU-written buffers by hash. Shown in the objects report as contract_census. |
| `TLG_VKB_COUNTER_VALUE_STREAM` | `0` = old way (default on) | debug | Writes a counter's value in the frame's command stream instead of from the CPU at record time. |
| `TLG_VKB_CUBE_AS_ARRAY` | `0` = old cube view (default on) | debug | Shaders see cube images as 2D arrays. |
| `TLG_VKB_DEAD_VIEW_CHECK` | value starting with `1` = on (default off) | debug | Race hunt: logs views destroyed soon after they were bound, with instance group traces. |
| `TLG_VKB_DEAD_VIEW_GUARD` | `0` = off (default on) | debug | A bound view that is dead, or points at a dead or odd buffer, is dropped and logged instead of crashing the GPU. |
| `TLG_VKB_DELETE_NOW` | value starting with `1` = on (default off) | debug | Deletes engine objects at the call instead of in stream order on the recording thread. |
| `TLG_VKB_DEPTH_CENSUS` | value starting with `1` = on (default off) | debug | In the shadow cascade passes: counts repeated objects, draws, copies and timing. |
| `TLG_VKB_DESTROY_DELAY` | graphics submits `3`-`600` (default 3) | debug | How long our objects stay alive after the engine deletes them. |
| `TLG_VKB_DEV_LOG` | value starting with `1` = on (default off) | debug | Writes the developer dumps at info level. |
| `TLG_VKB_DLAA_FALLBACK` | `0` = old way (default on) | test | DLAA that cannot run hands over to FSR 4 or FSR 3.1. With 0, it is FSR 3.1 without DLSS and no AA if DLSS fails. |
| `TLG_VKB_DLSS_LINEAR_INPUT` | `0` = old way (default on) | debug | The DLSS upscale is told that its picture is in linear light (the HDR flag). With 0 it is not, and moving things can leave a black trail in dark fog (issue 195). |
| `TLG_VKB_DRAW_CENSUS` | value starting with `1` = on (default off) | debug | From submit `TLG_VKB_IMAGE_DUMP_AT`, for about 8 submissions, writes one line per draw to log/vkb_draw_dump.txt. |
| `TLG_VKB_DRAW_CENSUS_TRIGGER` | file path (default unset) | debug | When this file appears, the draw census runs again (its first line is the label) and the file is deleted. |
| `TLG_VKB_DRAW_DUMP` | hex shader hash (default off) | debug | The 100th, 400th and 1000th draw of that shader write what it samples to log/vkb_draw_dump.txt. |
| `TLG_VKB_DRAW_DUMP_EVERY` | number (default 0 = off) | debug | Also dumps every n-th use of the `TLG_VKB_DRAW_DUMP` shader. |
| `TLG_VKB_DUMP_MIPS` | value starting with `1` = on (default off) | debug | Image dumps also write the view's smaller mip levels. |
| `TLG_VKB_DUMP_SPV` | comma list of hex shader hashes (default none) | debug | Writes those shaders' compiled files to log/vkb_spv/. |
| `TLG_VKB_EARLY_COMPUTE_FENCE` | value starting with `1` = on (default off) | test | Kill experiment: runs a compute submit's records at once without waiting for the GPU. |
| `TLG_VKB_EVENT_VERIFY` | value starting with `1` = on (default off) | debug | Checks our three event tasks against the engine's. |
| `TLG_VKB_FAST_KEY` | `0` = full key (default on) | test | Uses a cheaper key to pick the pipeline variant. |
| `TLG_VKB_FAST_ROW` | `0` = off (default on) | test | Builds draw data rows from per-thread tables by engine object id. |
| `TLG_VKB_FAST_ROW_VERIFY` | value starting with `1` = on (default off) | debug | Builds both rows, draws the old one, and counts differences. |
| `TLG_VKB_FG` | `dlss`, `fsr`, anything else = off (default unset = follows the in-game row) | test | Fixes frame generation for the session and greys the in-game row. The benchmark sets it to 0. |
| `TLG_VKB_FG_LIVE` | `0` = old rule (default on) | test | Read by the launcher and the engine. The in-game Frame generation row switches live. With 0, the launcher passes `TLG_VKB_FG` instead. |
| `TLG_VKB_FILL_READERS` | value starting with `1` = on (default off) | debug | Writes log/vkb_fill_readers.txt: in-place fill targets and who reads them. |
| `TLG_VKB_FLAT_CENSUS` | value starting with `1` = on (default off) | debug | Logs what compiled shaders read from flat user data. |
| `TLG_VKB_FRAME_VERIFY` | text containing `jobs` = on (default off) | debug | Runs the engine's frame job calls and compares their results with ours. |
| `TLG_VKB_FSR4` | `0` = off (default on) | test | FSR 4 anti-aliasing. With 0, fsr4 runs as FSR 3.1, auto picks DLAA, and the FSR 4 device features are not asked for. |
| `TLG_VKB_FULL_BARRIERS` | value starting with `1` = on (default off) | debug | Every barrier waits for all earlier GPU work. |
| `TLG_VKB_FULL_COMPUTE_KEY` | value starting with `1` = on (default off) | debug | Kill experiment: the compute shader key includes every descriptor word read. |
| `TLG_VKB_GAME_FIX_CAPS` | `0` = old way (default on) | test | The game-fix 30 FPS caps (slow motion and others) beat a fixed frame limit, and the slow-motion cap keeps the game step. With 0, the fixed limit wins. |
| `TLG_VKB_GD_CENSUS` | value starting with `1` = on (default off) | debug | Per-draw research census for GPU-driven drawing. |
| `TLG_VKB_HAZARD_LOG` | value starting with `1` = on (default off) | debug | Logs why barriers 150,000 to 150,400 were made, to log/vkb_hazards.txt. |
| `TLG_VKB_HDR_TEST` | `1`/`true` = on (default off) | test | Offers HDR10 to the game when the screen has no HDR10 mode; the screen stays SDR. Also needs HDR to be allowed. |
| `TLG_VKB_HOIST_UPLOADS` | value starting with `1` = on (default off) | test | Moves CPU data copies earlier when the command buffer has not touched the target yet. |
| `TLG_VKB_ID_CENSUS` | value starting with `1` = on (default off) | debug | Checks whether engine object ids are dense. |
| `TLG_VKB_IMAGE_DUMP_AT` | graphics submit number (default 2600) | debug | Start point for the image dumps and the draw census. |
| `TLG_VKB_IMAGE_DUMP_CS` | hex compute shader hash (default off) | debug | Dumps the images of the n-th dispatch of that shader, counted from `TLG_VKB_IMAGE_DUMP_AT`. |
| `TLG_VKB_IMAGE_DUMP_NTH` | number (default 0) | debug | Which match the image dump takes. |
| `TLG_VKB_IMAGE_DUMP_PS` | hex pixel shader hash (default off) | debug | Dumps the images of the n-th draw with that shader. |
| `TLG_VKB_JOB_POOL` | `0` = off (default on) | test | Reuses job memory by size. |
| `TLG_VKB_KEY_CHECK` | value starting with `1` = on (default off) | debug | Builds both the fast and the full variant key and counts differences (should be 0). |
| `TLG_VKB_LAG` | value starting with `1` = on (default off) | test | Kill experiment: a submit waits only for the previous graphics frame, and fences run a frame early. |
| `TLG_VKB_LANTERN_CENSUS` | value starting with `1` = on (default off) | debug | Counts the binds of the four lantern particle shaders. |
| `TLG_VKB_LANTERN_WAITS` | `0` = off (default on) | test | Skips write-after-write waits between the four lantern particle shaders. |
| `TLG_VKB_LAP_FENCE` | number of submits (default 0 = off) | test | The engine thread waits until the GPU has finished the graphics submit that many submits back, so a frame cannot draw with the next frame's constants. |
| `TLG_VKB_LATE_IMAGES` | value starting with `1` = on (default off) | test | A draw keeps only the engine view ids of its images; our views are found later on the recording thread. Ignored when draw dumps or the draw census are on. |
| `TLG_VKB_LEAF_AO` | any value (default unset) | player | Read but has no effect in this build: logs a warning to use `TLG_LEAF_AO` or the Extras setting Realistic tree shade. |
| `TLG_VKB_LEAN_TIMES` | value starting with `1` = on (default off) | debug | Times the batched (lean) draw path. |
| `TLG_VKB_MATERIAL_VERIFY` | value starting with `1` = on (default off) | debug | Runs our material scroll math on a copy, runs the engine's version for real, and compares the fields. |
| `TLG_VKB_MEMO` | `0` = off (default on) | test | Each thread remembers its last lookups (buffer windows, views, samplers) so repeated draws skip them. |
| `TLG_VKB_NO_ASYNC_DISPATCH` | value starting with `1` = on (default off) | test | Kill experiment: skips all async compute dispatches. The picture is wrong. |
| `TLG_VKB_NO_DISPATCH` | value starting with `1` = on (default off) | test | Kill experiment: does everything for a compute dispatch except the dispatch itself. |
| `TLG_VKB_NO_DISPATCH_BARRIER` | value starting with `1` = on (default off) | test | Kill experiment: no barriers before compute dispatches. |
| `TLG_VKB_NO_DRAW` | value starting with `1` = on (default off) | test | Kill experiment: does everything for a draw except the draw itself. |
| `TLG_VKB_NO_DRAW_BARRIER` | value starting with `1` = on (default off) | test | Kill experiment: no barriers before draws. |
| `TLG_VKB_NO_DRAW_RECORD` | value starting with `1` = on (default off) | test | Kill experiment: the draw's pipeline is found but nothing is recorded. |
| `TLG_VKB_NO_DRAW_RECORD_AFTER` | graphics submit number (default 0 = off) | test | The same as `TLG_VKB_NO_DRAW_RECORD`, but only from that submit on, so the game can load first. |
| `TLG_VKB_NO_PASS_BARRIER` | value starting with `1` = on (default off) | test | Kill experiment: no full barrier when a render pass changes. |
| `TLG_VKB_NO_RECORD` | value starting with `1` = on (default off) | test | Kill experiment: compute shaders are only compiled, never recorded. |
| `TLG_VKB_NO_STAMPS` | value starting with `1` = on (default off) | test | Kill experiment: no GPU timestamps. |
| `TLG_VKB_O2_TWICE` | value starting with `1` = on (default off) | debug | Computes the fixed state and the variant key a second time and throws them away, to measure what they cost. |
| `TLG_VKB_OVERLAP` | `0` = off (default on) | test | A submit does not wait for its GPU work; a completion thread runs its records in order. With 0, every submit waits and the recording thread is off too. |
| `TLG_VKB_OVERLAP_CENSUS` | value starting with `1` = on (default off) | debug | Measures how much GPU work overlaps per batch. Run it with `TLG_VKB_RECORDERS=1`. |
| `TLG_VKB_PAR_COPYBACK` | value starting with `1` = on (default off) | debug | With `TLG_VKB_PAR_INLINE=1`: copies the worker's saved context words back over the engine's context after the inline pass, to test whether the end state is the difference. |
| `TLG_VKB_PAR_DECAL` | `0` off (default), `1` on, `2` check | test | The decal pass's draws on a pass worker. `TLG_VKB_PAR_DECAL_MIN`: draws from which it pays (8). Live: `/test_delay?par_decal=`, `par_decal_min=`. |
| `TLG_VKB_PAR_DECAL_MIN` | number of draws (default 8) | test | From how many draws on the decal pass goes to a pass worker (`TLG_VKB_PAR_DECAL`). |
| `TLG_VKB_PAR_GBUFFER` | value starting with `1` = on, anything else = off (default: on when `TLG_VKB=1`) | debug | Draws the G-buffer passes on the parallel pass workers; `0` gives them back to the engine's own loop (issue 130 bisect). |
| `TLG_VKB_PAR_GCHUNKS` | number of chunks (default 2; capped by the pass workers) | test | How many chunks a split G-buffer worker pass is cut into (equal shares of the primitives); also live via `/test_delay?gchunks=N`. |
| `TLG_VKB_PAR_GSPLIT` | `0` = off (default on) | debug | Splits each G-buffer worker pass into chunks over both pass workers; `0` keeps the pass whole on one worker. Also live via `/test_delay?gsplit=0\|1`. |
| `TLG_VKB_PAR_INLINE` | value starting with `1` = on (default off) | debug | Runs the parallel pass worker's code on the engine's own thread, without a placeholder, to test the worker's inputs without another thread. |
| `TLG_VKB_PAR_MOVED` | value starting with `1` = on (default off) | debug | Census: before a worker pass, notes each batch's constant buffer and vertex buffer, to find what moves while the worker runs. |
| `TLG_VKB_PAR_REAL_BUFFERS` | value starting with `1` = on (default off; only with `TLG_VKB_PAR_INLINE=1`) | debug | The worker's matrices and instance data go into the engine's real buffer objects, as on the serial path, instead of the worker's own copies. |
| `TLG_VKB_PAR_REAL_RS` | value starting with `1` = on (default off; inline mode only) | debug | The worker writes its per-draw render-state buffers into the engine's real buffers instead of its own staging copies. |
| `TLG_VKB_PAR_SUN` | `0` = off (default on) | speed | The sun's two near shadow maps are drawn by a pass worker, as the spot lights' shadows already are. Counts outdoors, where they are up to half of all draws. Live: `/test_delay?par_sun=`. |
| `TLG_CARD_LANES` | `1` = on while the card is the limit (a picture is finished on the card about one picture time after it was handed over), `3` = always on, `2` = the queues are there, switched live with `/test_delay?card_lanes=0`, `1` or `auto` (default off; new engine only; `1` leaves them out with the integrated engine preset, where they cost 1 to 3 %) | test | Three lanes on the card (issue 91): the drawing on the graphics queue, what prepares the next picture (skinning, normals, water, leaves, plants, wetness) and particles with fog each on a compute queue beside it. A lane waits for another only where they use the same memory. `/card_lanes` tells what went where; `/test_delay?post_queue_check=1` checks for missing waits (slow). |
| `TLG_VKB_POST_QUEUE` | `1` = on (default off; new engine only) | test | The first picture effects (glow, depth of field, last effects of the picture before) run on a second compute queue of the card, beside the depth passes and the G-buffer, as on the console. Not with anti-aliasing of ours, upscaling or frame generation: then as before. With `1` at the start, live: `/test_delay?post_queue=0\|1`; `post_queue_check=1` (or `TLG_VKB_POST_QUEUE_CHECK=1`) counts work beside it that touches the same memory. Counters: `/stats` `effects_queue`. |
| `TLG_VKB_POST_QUEUE_CHECK` | `1` = on (default off) | debug | Checks every pair of jobs on different queues of the card for a missing wait (slow). Live: `/test_delay?post_queue_check=1`. |
| `TLG_VKB_PAR_REPLAY` | `0` off (default), `1` on, `2` check | test | The other generated passes' draws on a pass worker. `TLG_VKB_PAR_REPLAY_PASSES` (bits, 7: 1 transparent, 2 depth, 4 G-buffer), `TLG_VKB_PAR_REPLAY_MIN` (8). Live: `/test_delay?par_replay=`, `par_replay_passes=`, `par_replay_min=`. |
| `TLG_VKB_PAR_REPLAY_MIN` | number of draws (default 8) | test | From how many draws on a generated pass goes to a pass worker (`TLG_VKB_PAR_REPLAY`). |
| `TLG_VKB_PAR_REPLAY_PASSES` | bits (default 7): 1 transparent, 2 depth, 4 G-buffer | test | Which generated passes go to a pass worker (`TLG_VKB_PAR_REPLAY`). |
| `TLG_VKB_PAR_SYNC` | value starting with `1` = on (default off) | debug | The engine's thread waits until each worker pass is done (no speed gain by design), to rule a timing race in or out. |
| `TLG_VKB_PAR_WORKERS` | 1..4 (default 2) | test | Number of worker threads that draw the parallel scene passes (shadow cascades and G-buffer). |
| `TLG_VKB_PAR_ZPASS` | value starting with `1` = on, anything else = off (default: on when `TLG_VKB=1`) | debug | Draws the shadow cascade passes (Z views 1 and 2) on the parallel pass workers; `0` gives them back to the engine's own loop. |
| `TLG_VKB_PASS_DUMP` | value starting with `1` = on (default off) | debug | Writes the GPU pass timings of about one frame (after 9,000 timed submissions) to a dump file; turns the detailed GPU timestamps on. |
| `TLG_VKB_PASS_STATS` | value starting with `1` = on (default off) | debug | Collects GPU pipeline statistics per pass (query pools); turns the detailed GPU timestamps on. |
| `TLG_VKB_PASS_TIMES` | value starting with `1` = on (default off) | debug | Times each engine pass function (Z, G-buffer, forward, decal) from entry to exit, with its draws and dispatches; shown under `pass_times` in `/stats`. |
| `TLG_VKB_PE_VERIFY` | list of pass codes: `sv`, `vl`, `tc`, `pf`, `lv` (default empty = off) | debug | For each named post-effect compute pass, the engine's own code runs too and our result is compared with it. |
| `TLG_VKB_PICTURE_SETTINGS` | letters of `f` (FSR 3.1 fallback), `s` (sharpening), `b` (scene bias), `a` (anisotropic filtering); `0` = none; empty or `1` = all (default `fsba`) | debug | Which picture settings the new engine applies; leave letters out to bisect a picture difference. |
| `TLG_VKB_PIPELINE_REFUSAL_STOP` | `1` = on; unset/other = off | debug | New engine: a graphics pipeline the driver refuses stops the game again (the old behaviour, exit code 23) instead of skipping its draws. Read once, at the first refusal. A lost device or no memory always stops (exit codes 25, 24). |
| `TLG_VKB_PIPELINE_WARM` | `0` = off (default on) | debug | After the shader pre-build, a background thread builds each listed pipeline once so the driver has it cached when the game needs it ("Building shaders NN%"). |
| `TLG_VKB_PIPELINE_WARM_KEEP` | `0` = off (default on) | debug | The pipeline warm-up keeps each pipeline it makes and gives it to the draw that needs it; `0` drops them and counts on the driver's cache, as before. |
| `TLG_VKB_PIPELINE_WARM_RECORD` | `0` = off (default on; needs the shader list's record-mode stages) | debug | The pipeline warm-up also builds the record-mode twins (the pipelines a pass's indexed draws use); `0` = plain pipelines only. |
| `TLG_VKB_PROBE_VERIFY` | value starting with `1` = on (default off) | debug | Our probe/cell layout is worked out without writing, the engine runs the tick, and the next tick compares the cells' segments. |
| `TLG_VKB_QUERY_CARRY` | value starting with `1` = on (default off) | debug | Old fix B for late readback query groups: carries them over a cycle, instead of the default lock-list fix (issue 1). |
| `TLG_VKB_R7_CENSUS` | value starting with `1` = on (default off) | debug | Census of buffer bindings as resolved against the engine object they came from, plus a prediction check of cascade draws (note 56). |
| `TLG_VKB_R7_CHECK` | value starting with `1` = on (default off) | debug | Checks each cached buffer window against a fresh lookup of the same range and counts differences. |
| `TLG_VKB_R7_VERIFY` | value starting with `1` = on (default off) | debug | On each hit of the record-mode pipeline cache, also runs the slow path and counts disagreements. |
| `TLG_VKB_READS_OUT_OF_BRANCH` | `0` = off (default on) | debug | Shader translation moves texture reads with automatic level choice out of per-pixel branches (issue 75); `0` = the old translation. |
| `TLG_VKB_RECORD` | `0` = off (default on) | debug | Record mode for the shadow cascade passes: their draws are recorded and batched per pass; `0` also turns off the shader list's record-mode stages. |
| `TLG_VKB_RECORDER` | `0` = off (default on; `TLG_VKB_OVERLAP=0` also turns it off) | debug | Records the Vulkan commands on our own recording thread; `0` runs every job at once on the calling thread. |
| `TLG_VKB_RECORDERS` | 1..4 (default 2) | test | Number of recording threads; the recorder thread becomes the resolver and hands whole submissions to them in turn. `1` = single recorder. |
| `TLG_VKB_RECORDER_SPIN_NS` | nanoseconds, 0 = off (default 0) | test | Adds that much busy time per draw job on the recording thread, to see if it is on the frame's critical path. |
| `TLG_VKB_RECORD_ALL` | `0` = off (default on) | debug | Record mode and draw batches for every pass, not only the shadow cascades (issue 130 bisect). |
| `TLG_VKB_RECORD_BATCH` | `0` = off (default on) | debug | Joins the record-mode indexed draws of a pass into one batched draw job; `0` sends each draw alone. |
| `TLG_VKB_REFUSE_PIPELINE` | comma list of hex shader program hashes (default unset = off) | test | New engine: a graphics pipeline with a vertex or pixel shader on the list is treated as refused by the driver, to prove the refusal path: one error line per pipeline, the pipeline is not retried, its draws are skipped and counted (`/stats` new engine `skipped.not_compiled`). Read once at start. |
| `TLG_VKB_REFUSE_PIPELINE_AT` | `set_layout`, `layout` or `pipeline` (default `pipeline`) | test | The build step at which `TLG_VKB_REFUSE_PIPELINE` forces the refusal: descriptor set layout, pipeline layout or the pipeline itself. Read once. |
| `TLG_VKB_RELEASE_AT_SUBMIT` | `0`, `1`, `2` (default) | debug | When the work of a game queue goes to the GPU. `1` = only after the game's submit of that queue, with the game's waits between its queues kept (issue 74, DarkPlace; the default before issue 85). `2` = in the order the game made it; only the physics' queue waits for its submit, and the copy inside the engine's Map is made once its caller has filled the block (issue 85). `0` = every cut sends all work made so far, Map copies too early (picture faults, comparison only). Live: `/test_delay?release=0`, `1` or `2`. |
| `TLG_VKB_RESOLVER_SPIN` | pause iterations, 0 = off (default 500) | test | How long the resolver spins on its queue before sleeping, saving the render thread a wake-up call. Live: `/test_delay?resolver_spin=`. |
| `TLG_VKB_ROW_BY_POINTER` | value starting with `1` = on (default off) | test | Finds buffer views, images and index buffers by their pointer and generation instead of reading the engine objects (no FPS gain measured). |
| `TLG_VKB_RS_DUMP` | text containing `s8` = on (default off) | debug | Dumps the cascade shadow constants' inputs and the engine's block for a few frames to `user/log/s8_dump.bin`. |
| `TLG_VKB_RS_VERIFY` | list of step codes: `s3`, `s4`, `s8`, `s12`, `s17` (default empty = off) | debug | For each named render-scene step, the engine's code runs too and our result is compared with it. |
| `TLG_VKB_SCHEDULER_WAKE` | `0` = off (default on) | debug | A backend wait that holds a game worker also signals the game's job scheduler so the worker pool stays awake (issue 78); `0` = the old wait. |
| `TLG_VKB_SHADER_CENSUS` | value starting with `1` = on (default off) | debug | Census of the input types each shader uses (costs a lock and a map lookup twice per draw). |
| `TLG_VKB_SHADER_LIST` | file path; `0` = no list (default `shader-list/shaders.tlgsl` next to the executable or one folder up) | test | Which shader list the new engine's shader pre-build and pipeline warm-up use. |
| `TLG_VKB_SHADER_LIST_RECORD` | `0` = off (default on; also off with `TLG_VKB_RECORD=0`) | debug | Uses the shader list's record-mode stages (needed for the record-mode pipeline warm-up). |
| `TLG_VKB_SHADER_MEMO` | `0`/`off`, `1`/`on`, `check` (default on; other values = off with a warning) | debug | Keeps every translated shader stage in memory for the session; `check` translates anyway and counts stored stages that differ. |
| `TLG_VKB_SHADER_PREBUILD` | `0`/`off`, `1`/`on`, `check` (default: follows the "Build shaders ahead" setting, on) | test | Keeps translated shader stages on disk and fills them with the background shader pre-build; `check` compares stored stages with fresh translations. |
| `TLG_VKB_SHADER_PREBUILD_DELAY_MS` | milliseconds (default unset = no delay) | test | Holds the background shader pre-build back that long, to test the stage-load waits. |
| `TLG_VKB_SHADER_PREBUILD_ENTRY_S` | seconds, 1..3600 (default 30) | test | A pre-build process stuck that long on one entry is restarted without it. |
| `TLG_VKB_SHADER_PREBUILD_JOBS` | number of processes, 1..32 (default half the CPU threads, at most 8) | test | How many shader pre-build processes run in parallel. |
| `TLG_VKB_SHADER_PREBUILD_PART_S` | seconds, 1..86400 (default 600) | test | A pre-build process running longer than this is stopped; its part goes on at the next start. |
| `TLG_VKB_SHADER_PREBUILD_TEST_STOP` | `<recipe file>.vkr:crash\|hang` or `<entry>:crash\|hang` (default unset) | test | Makes a pre-build process crash or hang at that recipe or entry, to prove a failing build never stops the game. |
| `TLG_VKB_SHADER_PREBUILD_WAIT_S` | seconds, 0..3600 (default 120) | test | Longest time a stage load (not the first of the session) waits for the background shader pre-build. |
| `TLG_VKB_SHADER_RECIPES` | `0` = off (default on) | debug | Records shader recipes into `<serial>-vkb-recipes` and imports them for the pre-build; `0` = none recorded or imported. |
| `TLG_VKB_SIDE_CENSUS` | value starting with `1` = on (default off) | debug | Counts which context and argument words the engine's still-running PS4 functions (clears, copies, transitions) change (note 76). |
| `TLG_VKB_SMAA` | `0` = off (default on) | debug | The new engine draws the menu's SMAA 1x filter; `0` = no SMAA and the menu row is greyed. |
| `TLG_VKB_SMAA_ROW_OFF` | `0` = off (default on) | debug | With the anti-aliasing row on Off, the game's own SMAA is cleared too; `0` = the old rule (cleared only while our AA runs). |
| `TLG_VKB_SPIN_NS` | nanoseconds, 0 = off (default 0) | test | Adds that much busy time per draw on the render thread, to measure how much of it is on the frame's critical path. |
| `TLG_VKB_SPLICE_AHEAD` | `0` = off (default on) | debug | The resolver does not wait at a worker pass that is still being made; `0` = it waits at each placeholder. Also live via `/test_delay?ahead=0\|1`. |
| `TLG_VKB_SPLIT` | jobs per submission, 0 = off (default 512; only with the recorder on) | test | The recording thread submits after that many jobs so the GPU starts on the frame early. |
| `TLG_VKB_STAGE_CENSUS` | value starting with `1` = on (default off) | debug | Counts how often a shader stage resolves to exactly the same bindings as at the previous draw (note 52). |
| `TLG_VKB_STALE_INSTANCES` | value starting with `1` = on (default off) | test | Brings back the old bug where a draw kept the instance count the decal loop left (A/B only). |
| `TLG_VKB_STAMPS` | value starting with `1` = on (default off) | debug | Turns on the detailed GPU timestamps (per kind, pass and dispatch) for the whole run; costs about 0.9 ms of GPU time a frame. |
| `TLG_VKB_STREAM_SWEEP` | value starting with `1` = on (default off with the new engine) | debug | Brings back the sweep of the game's command list for sync packets under the new engine (the behaviour before 2026-11-19). |
| `TLG_VKB_TAA` | `0` = off (default on) | debug | The new engine's TAA (the normal renderer's TAA shader at native size); `0` = TAA falls back to FSR 3.1 with a fault line. |
| `TLG_VKB_TARGETS_FIXED` | value starting with `1` = on (default off) | test | Colour render targets are made without the mutable-format flags so the driver can compress them (wrong picture where a target is read in another format). |
| `TLG_VKB_TARGET_CENSUS` | value starting with `1` = on (default off) | debug | At each pipeline variant compile, compares each bound target's engine description with the PS4 register block (note 77). |
| `TLG_VKB_TARGET_CHECK` | value starting with `1` = on (default off) | debug | Builds both target descriptions at every variant compile, counts differences and lists the first ones. |
| `TLG_VKB_TARGET_MEMO` | `0` = off (default on) | debug | Each thread reuses the render target attachments of its last draw while the target set is unchanged (issue 82). |
| `TLG_VKB_TASK_READY_CENSUS` | value starting with `1` = on (default off) | debug | Times when the AnimationTick task is enqueued against its start and against the readback wait, with call chains. |
| `TLG_VKB_TASK_RUN_CENSUS` | value starting with `1` = on (default off) | debug | Notes each task the game's scheduler runs, by name and run function. |
| `TLG_VKB_TEST_DOUBLE_LOOKUP` | value starting with `1` = on (default off) | test | Runs every buffer lookup twice, to measure what the address lookups cost (picture stays right). |
| `TLG_VKB_TEST_DROP_INLINE` | value starting with `1` = on (default off) | test | Drops the decal loop's inlined draw again (A/B only). |
| `TLG_VKB_TEST_EQ_BIAS` | float, 0 = off (default 0) | test | Applies that depth bias to draws with colour targets that depth-test without writing depth. |
| `TLG_VKB_TEST_LEAN_FREE` | value starting with `1` = on (default off) | test | Kill experiment (wrong picture): each draw reuses the previous draw's row and index buffer, no lookups. |
| `TLG_VKB_TEST_NARROW_DST` | value starting with `1` = on (default off) | test | Barriers wait only in the stages of the conflicting command; not correct, for measuring only. |
| `TLG_VKB_TEST_NODEPTH_PS` | pixel shader hash in hex, 0 = off (default 0) | test | Turns the depth test off for draws of that pixel shader. |
| `TLG_VKB_TEST_NO_CAPTURE` | value starting with `1` = on (default off) | test | Kill experiment (nothing is drawn): every draw returns before our capture, giving the FPS ceiling of the engine alone. Also live via `/test_delay?no_capture=1`. |
| `TLG_VKB_TEST_NO_DRAW_COMMANDS` | value starting with `1` = on (default off) | test | Kill experiment (nothing is drawn): draw jobs resolve but record no commands. |
| `TLG_VKB_TEST_PS_PROBE` | pixel shader hash in hex, 0 = off (default 0) | test | For that pixel shader, render target 3 gets the first texture sample's coordinates and a barycentric weight, for a G-buffer dump. |
| `TLG_VKB_TEST_RAW_ONLY` | value starting with `1` = on (default off) | test | Kill experiment (nothing is drawn): each draw does only the CPU part of a raw capture, then is dropped. |
| `TLG_VKB_TEST_SHADOW_BIAS` | `<constant>,<slope>` floats (default off) | test | Applies that depth bias to every draw into a pass without colour targets. |
| `TLG_VKB_TEST_SKIP_ASYNC_HASHES` | comma list of shader hashes in hex (default empty) | test | Skips the async compute dispatches of those shaders (wrong picture). |
| `TLG_VKB_TEST_SKIP_CS_WAW` | value starting with `1` = on (default off) | test | Skips the barrier between compute buffer write-after-write pairs, for measuring only. Also live via `/test_delay?no_cs_waw=1`. |
| `TLG_VKB_TEST_SKIP_DRAW_PS` | comma list of pixel shader hashes in hex (default empty) | test | Skips draws of those pixel shaders (visual bisect; wrong picture). |
| `TLG_VKB_TEST_SKIP_HASHES` | comma list of shader hashes in hex (default empty) | test | Skips the device-context compute dispatches of those shaders (wrong picture). |
| `TLG_VKB_TEST_STATE_ONCE` | value starting with `1` = on (default off) | test | Kill experiment (wrong picture): dynamic state is sent once per command buffer instead of every draw. |
| `TLG_VKB_TEST_ZPASS` | `skip` or `nodraw` (default off) | test | `skip` drops the shadow cascade passes whole; `nodraw` runs the engine's loop but drops our per-draw work (A/B only). |
| `TLG_VKB_TIMES` | value starting with `1` = on (default off) | debug | Turns on the per-draw and per-dispatch capture timers (they cost about 0.2 us per draw). |
| `TLG_VKB_TRANSLATE_FAST` | `0` = off (default on) | debug | Faster shader translation that gives the same output word for word; `0` = the slower path. |
| `TLG_VKB_TRANSLATE_REUSE` | `0` = off (default on) | debug | Reuses a shader translation from this session when the code and its settings match. |
| `TLG_VKB_UPSCALE` | `0` = off (default on) | debug | The new engine renders at the Quality row's size and upscales (DLSS / FSR); `0` = renders at output size and the menu rows are greyed. Read by the game and the launcher. |
| `TLG_VKB_WAITRENDER_CENSUS` | value starting with `1` = on (default off) | debug | Counts the call chains of every RenderDev::WaitRender call and how many found the render busy. |
| `TLG_VKB_WIDE_CULL` | `0` = off (default on) | debug | Runs the game's 1x1x1 cull compute loop as a wide grid of groups; `0` = the game's loop as it is. |
| `TLG_VKB_WORK_CENSUS` | value starting with `1` = on (default off) | debug | Counts every engine work call the hooks see (fills, copies, clears, draws, dispatches) by kind, call site and bytes. |
| `TLG_VKB_XESS` | `0` = off (default on; Windows) | debug | The new engine runs XeSS native AA when chosen; `0` = FSR 3.1 with a notice. |
| `TLG_VKB_ZPASS_CENSUS` | value starting with `1` = on (default off) | debug | Read-only scan of each Z pass before it runs: batch shapes, reasons the generator would give up, the engine loop's draws and time (note 107). |
| `TLG_WET_GEN` | `0` = off, other values = on (default on with the new engine or our pass loops) | debug | Our own loop for the wet pass replaces the engine's; `0` gives it back. |
| `TLG_WORLD_OFF` | comma list of parts, e.g. `manager`, `after`, `physics`, `bridge`, `sensors` (default empty) | debug | Gives the named game-world per-frame tasks back to the engine instead of our code. |
| `TLG_X_CTX_CENSUS` | value starting with `1` = on (default off) | debug | Experiment: arms write watches on the engine's draw context fields in rounds and writes the writing instructions to `user/log/ctx_writers.json`. |
| `TLG_X_NO_RECORD` | value starting with `1` = on (default off) | test | Experiment: every draw is taken over and dropped (no record, no PS4 packet), to measure the translation cost. |
| `TLG_ZPASS_GEN` | `0` = off, other values = on (default on) | debug | Our generator draws the Z passes instead of the engine's depth loop; a pass it declines runs the engine's loop. |
| `TLG_ZPASS_GEN_VIEWS` | list of view types, `,` or `+` separated (default `0,1,2,5,6,7`; `1,2` under the new engine with the engine's pass loops) | debug | Which Z pass view types the Z pass generator handles. |
| `TLG_FG_BLUR_HALF` | `0` = off (default on) | debug | New engine: the game's motion blur is halved while frame generation shows a made-up frame between every two game frames; 0 = the full blur. |
| `TLG_FSR_FG_HUDLESS` | `0` = off (default on) | debug | New engine, FSR frame generation: hands over the frame without the interface as an input; 0 = only the display buffer. |
| `TLG_LEGACY_SOLDIER_LATE_STEP` | `1` = on (default off) | debug | A soldier's post-physics animation step runs late again, as before (dead soldiers could spin or freeze). |
| `TLG_LEGACY_TEXTURE_MAPS` | `1` = on (default off) | debug | New engine: a mapped texture is read back from the texture's memory again, as before, instead of from the map's block (issue 259). |
| `TLG_REFLEX` | unset = on while DLSS frame generation runs; `0` off; `1` always; `boost` on with the driver's clock boost | player | NVIDIA Reflex in the new engine. |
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
| `TLG_FSR4CAP_SHELL` | any non-empty value (script sets 1 itself) | build | Tells tools/fsr4cap/build_assets.sh it already runs inside its nix-shell, so it does not re-enter. |
| `TLG_FSR4_MODELS` | space-separated models (default `native quality balanced performance ultraperf drs`; packages use `native`) | build | Which FSR 4 v07 models fetch_fsr4_assets.sh downloads. |
| `TLG_FSR4_TIERS` | space-separated tiers (default `1080 2160`) | build | Which FSR 4 output-size tiers fetch_fsr4_assets.sh downloads. |
| `TLG_GAME_DIR` | path (default: game folder setting) | player | Overrides the game folder; tlg_run always honours it, the Tk launcher only under RecompLauncher (which sets it). |
| `TLG_INSTALL` | path (unset: --install is required) | test | Scene check (tools/scene-check): default game install folder when --install is not given. |
| `TLG_IN_NIX_SHELL` | any non-empty value (script sets 1 itself) | build | Tells build.sh it already re-ran inside nix-shell. |
| `TLG_LTO` | CMake bool ON/OFF (default OFF on Windows/MSYS2, ON on Linux) | build | Passed to CMake as -DTLG_LTO: link-time optimization of the GPU library. |
| `TLG_MODS_CONFIG` | path (default <user dir>/mods.json) | test | File holding which cheat mods are enabled or disabled. |
| `TLG_PROC` | process name (default `tlg-probe`) | test | Name of the game process `tools/vkb-sweep/memsample.sh` samples for its once-a-second memory log. |
| `TLG_NVIDIA_LIB_DIR` | path (default unset) | player | Extra folder searched first for the host NVIDIA Vulkan driver library by the Linux package. |
| `TLG_PACKAGE_NAME` | name (default $PORT_SLUG-linux-x86_64 / $PORT_SLUG-windows-x86_64) | build | Name of the package folder and archive made by packaging/*/package.sh. |
| `TLG_PGO` | generate \| merge \| combine \| use \| off (default: use when the chosen profile exists) | build | build.sh: profile-guided build of the GPU library (instrumented build, merge recordings into one engine's profile, rebuild the combined profile, or use a profile). |
| `TLG_PGO_ENGINE` | new \| old (required with TLG_PGO=merge) | build | build.sh: the engine the recording ran on; the recordings go into pgo/new-engine.profdata or pgo/old-engine.profdata and the combined pgo/tlggpu.profdata is rebuilt (new engine weighted 2, old 1). |
| `TLG_PGO_PROFILE` | both \| new \| old (default both) | build | build.sh: profile to build with: the combined pgo/tlggpu.profdata, or one engine's own. |
| `TLG_REQUIRE_DLSS` | 1 (default) / 0 | build | Packaging fails if the DLSS bridge/runtime is missing from out/; 0 packages without DLAA. |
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
| `TLG_LAUNCHER_NOTICE` | `0` = off (default on) | debug | The launcher's one-time message that the Arico Engine is now the default renderer (owner 2026-12-25; settings.json `arico_notice_shown`). `0`: never shown (the tests set it: a message box waits for a click). |
| `TLG_LAUNCHER_XIM` | 1 / 0; unset = automatic | player | The Tk launcher's X input method (XIM): on to type with an input-method engine (Chinese, Japanese, Korean) in its fields, off for a fast start. Automatic: on only when the desktop has such an engine set up (GNOME input sources, ibus preload engines, fcitx profile; not known: off on Wayland, on on X11). With ibus behind XWayland, XIM held the window back for about a minute (launcher/input_method.py). |
| `TLG_USER_DIR` | path (default: pointer file, else <port>/user) | player | Data folder for saves, tlg.ini, mods and caches; wins over the pointer file; tests set it. |
| `TLG_VULKANINFO` | program (default `vulkaninfo`) | debug | vulkaninfo program used for VRAM heaps, the report page and --vulkan-info. |
| `TLG_SYMBOLIZER` | path to llvm-symbolizer (default: the MSYS2 llvm-symbolizer.exe) | debug | Symbolizer the dev MCP tool `tools/dev/shadps4_mcp.py` uses to turn port addresses into function names. |
| `TLG_VKB_UI_CANVAS` | `0` = off (default on; new engine only) | debug | The launcher lays the interface out on a canvas of the frame's shape for frames taller than 16:9; `0` = the 1920x1080 interface stretched. |
| `TLG_VKB_UI_HINT_EDGE` | `0` = off (default on; new engine only) | debug | The launcher anchors hint boxes to the right edge on frames wider than 16:9; `0` = where a 1920-wide layout puts them. |
| `TLG_PORT_DIR` | path (default: found next to the launcher) | test | QML launcher outside a release: the port folder to use. |
