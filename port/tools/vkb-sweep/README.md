# vkb-sweep: comparable pictures of the scenes

No AI inside. The scripts run on the Linux test box and on Windows (there: see "Windows" below).
To check a code change of the new engine against itself, pass or fail, use the picture gate: `GATE.md`.

They take the same picture of one scene in two takes, run that over a list of scenes, and measure how
far two pictures differ.

**About the names below.** "New engine" (`VKB` = 1) is the Arico Engine, the only one in the port now. "Normal
renderer" (`VKB` = 0) is the Classic Engine, which is gone after v0.99.3. A take with `VKB` = 0 no longer works with
a current build. The parts that compare the two are kept because the answer-key pictures and noise lists made with
the normal renderer are still used as reference.

```
source /home/runner/loop/build-env
python3 shot.py OUT STAGE SCENE VKB TAKES [--cam "X Y Z PITCH YAW"] [NAME=VALUE ...]
python3 sweep.py OUT VKB TAKES [--scenes FILE] [NAME=VALUE ...]
python3 compare.py A.png B.png [DIFF.png]
```

`compare.py` leaves out a scene that is a confirmed line of `log-only.txt` (the folder name `STAGE__SCENE` is matched): it prints `log only: ...` and counts nothing, so a medium check can never count such a picture for or against a fix. Switch: `COMPARE_LOG_ONLY=0` compares them anyway. Exit code stays 0 for a skipped scene; no script in this folder reads it. (Owner 2026-11-19, issue 36.)

Example:

```
python3 shot.py ~/vkb-shots s13_FirstFlight FF_b01_EnterGarden 0 2
python3 shot.py ~/vkb-shots s13_FirstFlight FF_b01_EnterGarden 1 2
python3 compare.py ~/vkb-shots/s13_FirstFlight__FF_b01_EnterGarden/vkb0_take1.png \
                   ~/vkb-shots/s13_FirstFlight__FF_b01_EnterGarden/vkb1_take1.png
```

## What one take does

1. Fresh start of the game with the save `../scene-check/start.save` (the player's save is put back after).
2. Waits for the title screen, then makes CONTINUE load `STAGE` / `SCENE` instead.
3. Waits until the load overlay has ended, then 8 s.
4. Hides Trico, switches to its own camera at a fixed position (set again every tick), freezes the game with its
   own pause (`SHOT_FREEZE`, see below; before 2026-12-08: game speed 0.001)
   (with `SHOT_EXPOSURE_S=N`: first N s at normal speed at that camera; `SHOT_EXPOSURE_S=steady`: until the game's
   exposure stops moving; see below).
5. Waits 4 s, logs the state (`shot state at picture paused=... speed=... cam=... trico=... boy=...`) and takes the
   picture of the game window on the virtual screen.

A take fails (and the script exits with 1) when a step does not happen in time, when the game ends, or
when the renderer that runs is not the one asked for (the new engine names itself in the log), or when
the picture is blank (one flat colour, such as a black screen: at least 99.5% of its pixels within 8 of
the most common colour). A blank picture is kept as `vkbV_takeN.blank.png`, never as a normal take.

The game runs on its own Xvfb (`SHOT_DISPLAY`, default `:93`) with `MESA_VK_WSI_DEBUG=sw`, so the picture
is what the game presented, taken the same way for both renderers. Fixed settings for every take:
`TLG_SKIP_LOGOS=1 TLG_FPS=unlocked TLG_HDR=0 TLG_FG=0 TLG_DLAA=1`; `TLG_VKB` is always set from the
`VKB` argument. Extra `NAME=VALUE` arguments go into the game's environment; no other `TLG_` setting of the
calling shell reaches the game.

## GPU memory guard

Why: on 2026-11-17 a test run of the new engine filled the GPU memory (GTT 31.5 of 33.4 GB). A game thread
then hung inside the AMD kernel driver, the process could not be killed, and the host had to be
power-cycled (issue 11). Killing the game before the memory is full avoids that.

- Before each take the script reads the GPU memory use (`/sys/class/drm/card*/device/mem_info_gtt_used`
  and `mem_info_vram_used`) and prints it. While the game runs, a thread reads it every 0.25 s (a GTT fill faster than that between two reads is not caught).
- When GTT use of any card passes the limit, the whole process group of the game gets SIGKILL at once.
  The take fails with `GPU memory guard: X GB used, limit Y GB (card, game killed)`, the remaining takes
  of the run are not started, and a line starting with `MAJOR:` is written to the journal
  (`SHOT_JOURNAL`, default `/home/runner/loop/journal.md`; printed instead when that file does not exist).
- The limit is on the absolute use, not on the growth during the take. When the use is already above the
  limit before the game starts, the take is not started.
- After each take the peak GTT and VRAM use of that take is printed.
- Switch: `SHOT_GTT_LIMIT_GB` (default `16`; 1 GB = 2^30 bytes). `0` switches the guard off. The normal
  renderer's garden take peaks at about 4.6 GB and the new engine's GPU pool at about 10.6 GB; runs that need more (for example a new engine change
  with a large GPU pool) raise the limit, they do not switch the guard off.
- Without those sysfs files (another GPU maker, Windows) the script says once
  `GPU memory guard: NOT ACTIVE` and runs without the guard.
- It is part of this test tool only: nothing in the game or the engine changes, and it costs nothing when
  the tool is not used.

## Leaving Trico visible (experiment, issue 20)

- Switch: `SHOT_TRICO` in the environment of `shot.py` (and so of `sweep.py`, which passes its environment on).
  `hide` (the default) keeps the recipe as it is. `show` leaves out the "hide Trico" step only: no
  `MS.CondorStopAll`, no `MS.InvisibleEntity`. The own camera, the freeze and every wait stay.
  The take's log then says `shot trico hide off (SHOT_TRICO=show)`.
- `away` (issue 260): hides him as `hide` does, then sends him 1000 units up with
  `MS.CondorSetPosition(Vector(185.5, 1000, -141.2))`. Without it his occluder spheres stay where he stood at the
  photo moment (it differs between takes) and darken nearby walls and floor by up to 60%, in both renderers.
  The log has `shot trico pos before/after X Y Z` and `shot trico away true ...`. On Windows set it the same way
  (`set SHOT_TRICO=away`) for both engines. An answer key made with `hide` does not match `away` pictures.
- Pictures with `show` hold a Trico that keeps moving, so they are not the same picture as a `hide` take:
  keep them in their own OUT folder, never mixed with an answer key made with `hide`.

## Game clock line

- Every take says how much GAME time passed between the end of loading and the photo steps, so a report can tell
  "the scene is at another moment" from "the renderer draws wrong": `shot game clock <game s> over <wall s> wall s
  (frames N, ...; ratio R game s per wall s)`. It stays in `vkbV_shot.txt`. Below 20 FPS the game moves its world
  by at most 50 ms per frame, so the same wall time is a different game moment on a slower build.
- How: one Lua tick (works with both renderers; no hook) sums the step the game hands every tick; it is removed
  at the photo. Switch: `SHOT_GAME_CLOCK=0` leaves it out (default on).

## Exposure settle (issue 254)

- Why: the game adapts its brightness (eye adaptation) over game time to what its camera sees: each frame it reads the
  scene's luminance back from the GPU and moves the exposure towards it. Game speed 0.001 freezes that state
  (measured); the pause slows it but does not stop it (measured 2026-12-09: the exposure still moved from 3.87 to 3.60
  in the 5 s after the pause when it had not settled; from a settled value it moves about 1%). Before
  this step the photo kept whatever the game had adapted to while its own camera still looked elsewhere, and where the
  game's camera looks in those seconds differs from take to take and between the two engines (timing). Measured on the
  box, s07_Alone AL_a01_MillerFall_01 after 20 s of play: normal renderer 4 of 5 takes darker and bluer than the new
  engine (up to 39% darker), the luminance read back at the photo the same in both; with 4 s at normal speed at the
  photo camera both match (fit 1.00, 0.32% of pixels off by more than 16).
- What: the photo steps run without the freeze step, the script waits `SHOT_EXPOSURE_S` seconds, then sends the freeze
  (`SHOT_FREEZE`). The log has `shot freeze later: ...` and `shot freeze true ... luminance=X`: X is the luminance
  the game read back at that moment, so two takes can be checked for the same exposure input.
- Switch: `SHOT_EXPOSURE_S` (seconds; default `0` = off, the freeze at once as before). `SHOT_LEAVEOUT=freeze` also
  leaves out the freeze. The boy and other moving things keep moving for those seconds, as in normal play.
- `SHOT_EXPOSURE_S=steady` (2026-12-09): instead of a fixed time, the game runs at normal speed
  at the photo camera until its own exposure value (`_default_env_pp.exposure`, the value the game moves towards the
  luminance it reads back) changes less than 1% over 2 s of game time and the luminance it reads less than 2%,
  then the freeze follows. The luminance is checked too: right after the camera cut it can still be moving (in the
  new engine it creeps for about 3 s), and with the exposure alone a cave take of the new engine was called steady
  after 1 s at 3.96 while the other engine settled at 3.63. At most
  `SHOT_EXPOSURE_MAX_S` seconds of wall time (default 40; on a slow machine game time runs slower than wall time);
  a take that does not settle says `exposure not steady within ...` and is
  taken anyway. Log lines: `shot exposure watch start X`, `shot exposure steady X after S s game time (N ticks)
  luminance Y`
  (or `shot exposure unknown`: the value could not be read for 10 ticks in a row, the freeze follows at once). The
  steady line ends in `(luminance 0: the camera sees nothing)` when the game's reading is 0 at that moment (camera
  inside geometry, or nothing drawn): such a take fails like a blank picture (`picture failed: the camera sees
  nothing ...`, kept as `.blank.png`). Ticks whose luminance cannot be read are left out of its check (`luminance not
  read` on the steady line when none could be). Why not 4 s: when the camera
  was inside a wall before the photo, the game reads luminance 0 and raises the exposure towards its maximum (both
  engines alike, 4.4 to 9.3 in 6 s); from there it takes about 10 s of game time to come back, and 4 s left the
  normal renderer's photo 2.1 brighter in mean (1.28% of pixels off by more than 16). Measured on the box,
  s07_Alone AL_a01_MillerFall_01 with the camera held 6 or 15 s inside a wall: with `steady` (7 takes per engine: 6
  with 6 s, 1 with 15 s in the wall) 12 of 12 good takes match
  a take without a wall (0.24 to 0.77% of pixels off by more than 16; takes without a wall among themselves 0.29 to
  0.45%). Time it
  takes per take on the box: 1 to 8 s of game time after a normal start, about 11 s after 6 s inside a wall; at the
  exposure's lower or upper limit (garden terrace, pit, canyon start) about 2 s.
- Every take now logs the exposure at the freeze (`shot freeze ... exposure=X`) and at the picture
  (`shot state at picture ... exposure=X`), and sweep.py keeps it per take (`exposure` in the result line) with the
  outcome of the wait (`exposure_settle`: `steady`, `steady, sees nothing`, `unknown`, `timeout`, or null without
  `steady`; `cut off` when the take ended during the wait). Nothing compares these values across takes yet: look
  for a take far from the others by hand. With a
  settled exposure the same camera gives the same value in every good take of either engine (3.55 to 3.57 in
  MillerFall); a take far off kept some other state from before the photo.
- What it does not prevent: in 2 of 10 normal-renderer takes with the camera held 6 or 15 s inside a wall, the photo
  camera still saw nothing for more than 10 s after the cut (all black, luminance 0), or the room behind the bridge was
  missing (luminance 0.154 instead of 0.122); the new engine never did (0 of 10). This is not exposure: it is the
  game's drawing state after the cut. A blank picture already fails the take; the
  missing room shows as an exposure far from the other takes (2.91 against 3.6).
- When to set it: whenever both engines are taken fresh in the same run (the Windows sweep, any paired check), set
  `SHOT_EXPOSURE_S=steady` (before 2026-12-09: 4) for both, together with `SHOT_TRICO=away`. Leave it off
  when comparing with pictures made without it, such as the box answer key (`/home/runner/sweep/answer-key`, 2026-11-18): there the extra seconds of
  movement raise the difference (SkyAthletics against the answer key: 4.53% of pixels off by more than 16 with it,
  the answer key's own take-to-take is 1.92%).

## Burst and another build (issue 327)

- `SHOT_BURST=N` takes N pictures per take instead of one: the usual first one (`vkbV_takeN.png`), then N-1 more,
  `SHOT_BURST_GAP_S` apart (default 0.2 s), named `vkbV_takeN_b02.png` and on. The game is paused at that point,
  so a still scene gives N equal pictures; one that changes between them flickers. Default 1 = as before.
- `SHOT_PORT=DIR` runs the game build in DIR (a worktree's `port` folder) with this copy of the script, so an older
  build is photographed with today's recipe. The GPU memory guard is the same. Default: the port folder of the script.

## threadcheck.py: threading self-check of the new engine (issue 327)

Catches mistakes in the order of work between the new engine's threads without the normal renderer as reference:
each scene is photographed with all threads on (set `T`, the defaults) and serial (set `S`), 2 takes each with a
burst of 5, and the threaded pictures must match the serial ones within the serial run's own noise.

- Serial set `S`: `TLG_VKB_PAR_ZPASS=0 TLG_VKB_PAR_GBUFFER=0 TLG_VKB_PAR_GSPLIT=0 TLG_VKB_RECORDERS=1
  TLG_VKB_SPLICE_AHEAD=0` (pass workers off for depth and G-buffer passes, no G-buffer split, one recorder, no
  run-ahead runners). Overlap stays on: with `TLG_VKB_OVERLAP=0` the engine has no measured answer to the game's
  visibility questions (log `open_item_D4-09`), so glare and flares may differ for that reason alone. `--sets T,S,S0`
  adds `S0` = `S` plus `TLG_VKB_OVERLAP=0` (recording on the engine's own thread too), reported apart, not in the verdict.
- Proof that each switch took effect: every take keeps the game's counters at the photo (`TAG.stats.json`); the
  report's switch table shows, per set, worker draws and worker tasks (0), G-buffer split passes (0), recorders (1),
  run-ahead on and its splices (off, 0), overlap. A serial set whose counters do not prove all of it gives
  `SERIAL NOT PROVEN`, a threaded set that did not really run its threads `THREADED NOT PROVEN`; neither is scored.
  The pass-worker block is missing when no pass was ever offered to a worker (the engine publishes it from the
  hand-over); it counts as 0 only with both worker switches set and the engine's other counters present.
- Refused: fewer than 2 takes or 2 pictures per take, and an `OUT` that already has takes (use a new one, or
  `--analyze` to score again). A take whose burst was cut short is left out and listed.
- Score, per tile of 16x9 (share of pixels off by more than 16): **flicker** = the threaded run changes within its
  bursts (the game stands still there) by more than the serial run + 5 points and more than twice that;
  **wrong state** = a threaded picture differs from the closest serial picture by more than the noise + 5 points and
  more than twice the noise (noise = change between takes of both runs, since the boy, grass and swinging things sit
  a little differently per take, and within the serial bursts). Either check = FLAGGED. Sheets (threaded | serial |
  difference 4x, or the two threaded pictures of a burst) of flagged scenes go to `OUT/sheets/`. A single
  whole-picture number does not work: in SF_c01 the missing lamp of issue 323 is 4.52% of the picture against a
  take-to-take noise of 4.50%; per tile it is 38.4% against 2.0%.
- Scenes: `threadcheck-scenes.txt` (5 scenes that each had a threading fault before), or `--scenes`.
- Run on the box: `source /home/runner/loop/build-env`, then
  `/home/runner/diag/venv/bin/python -I threadcheck.py OUT [--build WORKTREE] [--env NAME=VALUE]` (numpy needed).
  About 2.5 minutes per scene and set with 2 takes. Exit code 0 = every scene CLEAN.
- What it does not see: only the photo moment of each scene with the game paused; a fault that needs
  movement, or only shows on another machine, is not caught.

## Freeze: the game's pause

- Why: the photo used to freeze the game with game speed 0.001, the photo mode's optional "Stop time" choice. Players
  freeze with the game's own pause (the photo mode default). At speed 0.001 the new engine breaks the water of
  s10_Pit s10_02_Pitfall_002 and s11_ColumnCorridor CC_switch_gateWater_02_001 within seconds (big dark quads), a
  fault of the test and not of play. Measured on the Linux test box (2026-12-08, 13 pictures 5 s apart): new engine at speed 0.001 up to 46% of pixels off by more than 16 against the normal renderer,
  with the pause 4.9% in all 13 (the normal renderer's own take-to-take is 5.7%).
- What: `if not TricoGame_IsGamePause() then luaCommand('trico pause') end`, plus a tick that pauses again every 30
  ticks when the game runs on (the photo mode does the same). Right after the command the game still says
  paused=false (so the `shot photo on` line shows `paused=false`); from the next frames on it is paused. Ticks keep
  running in the pause, so the camera tick still holds the pose. The log has `shot photo on ... paused=...`, `shot freeze tick 30 paused=...`,
  `shot freeze pause again at tick N` (when it had to pause again) and, at the picture,
  `shot state at picture paused=... speed=... cam=X,Y,Z trico=X,Y,Z boy=X,Y,Z`.
- Switch: `SHOT_FREEZE=pause` (default) or `SHOT_FREEZE=speed` (game speed 0.001, the way before 2026-12-08; the game
  gets `TLG_GAME_STEP=game` with it, see "Speed 0.001 needs the game's own step" below).
  `SHOT_LEAVEOUT=freeze` leaves the freeze out (`speed` is still taken as the old name of that step).
- Saved data: the box answer key (`/home/runner/sweep/answer-key`, 2026-11-18), the noise masks of `noise-ignore.txt`
  and the take-to-take numbers were made with speed 0.001. On 6 scenes a normal-renderer take with the pause differs
  from answer-key take 1 about as much as the answer key's own take 1 and take 2 differ (at most 1.09 times as much:
  6.85% against 6.31% at CC_switch_gateWater_02_001), so on these scenes checks against it stay valid (the other
  scenes are not measured). `SHOT_FREEZE=speed` gives the
  same freeze as before (the steps around it log a little more: the state line, `paused=`).

## Speed 0.001 needs the game's own step (issue 409, 2026-12-29)

- Why: the game cuts its step to whole 1/360 s, so at game speed 0.001 the step is 0 and the world stands still. That
  is how the answer key (normal renderer, 2026-11-18) was made. Since 2026-11-21 unlocked mode, which shot.py starts,
  also turns on the continuous step (`TLG_GAME_STEP=raw`, set by tlg_run.py): the game gets the uncut tiny step, the
  world creeps, and torch, fire-bowl and lantern flames go out (only sparks are left, the light on the walls stays).
  The water of issue 290 breaks the same way. Measured on the Linux test box (2026-12-29, one-engine build ecc6e2d2,
  s05_Attacked AT_PullSwitch_002): speed 0.001 with the continuous step, flames out in 6 of 10 takes (and they stay
  out 8 s later); speed 0.001 with `TLG_GAME_STEP=game` 0 of 6; the pause 0 of 2; normal speed 0 of 2.
- What: with `SHOT_FREEZE=speed` the game gets `TLG_GAME_STEP=game` (`FREEZE_GAME_ENV`); `TLG_GAME_STEP=...` given as
  NAME=VALUE still wins. The take prints `freeze: game speed 0.001, TLG_GAME_STEP=game`. The pause needs nothing:
  a paused game has step 0 in every step mode.
- Not changed: the default freeze (the pause), and play (the game's photo mode has no "Stop time" any more, so
  players never reach speed 0.001).

## Output

`OUT/STAGE__SCENE/` holds `vkbV_takeN.png`, the game log of each take (`vkbV_takeN.log`) and `camera.txt`.
The fixed camera comes from the game's own camera in the first take ever made of that scene; every later
take of either renderer uses the same `camera.txt`, so all pictures of a scene are from the same spot.
An existing picture or log is never overwritten: new takes get the next free number. The save is backed up
to `OUT/save_backup` for the run and put back at the end; a backup left from a broken run stops the next run.

Keep `OUT` outside the repository: pictures of the game go only to the `shots` branch of the work repo, never into a code branch.

## sweep.py: a list of scenes

One command for a list of scenes and one renderer, unattended. Every take is one run of `shot.py`, so every
take is a fresh game start with the GPU memory guard and the fixed recipe above.

- The list: by default every point of `../scene-check/scenes.json` minus the three the scene check skips
  (`SKIP` in `scene_check.py`, read from there so there is one list) and the one of `PICTURE_SKIP` in `sweep.py`
  (s07_Alone AL_a01_SkyAthletics_01: the photo camera ends inside a wall): 218 scenes, in story order.
  `--scenes FILE` takes `STAGE SCENE` lines instead.
- Counters: the debug server is on for every take (`TLG_DEBUG_SERVER_PORT=8790` unless given), and `shot.py`
  keeps `/stats` and `/native` at the moment of the picture as `vkbV_takeN.stats.json` and `.native.json`.
  (`shot.py` does this whenever `TLG_DEBUG_SERVER_PORT` is above 0; without it, nothing changes.
  `TLG_DEBUG_SERVER_PORT=0` given to the sweep switches the server and the counters off.)
  The server is on for both renderers, so the answer key and the new engine's takes are made the same way.
  It answers only when asked (twice per take, after the picture). Checked on one scene only: the garden's
  take-to-take noise with it on (0.348% above 16, 0.155% above 32) is inside the range measured without it
  in issue 9 (0.185-0.372% and 0.070-0.172%).
- One result line per scene (JSON) in `OUT/results-vkbV.jsonl`, written as soon as the scene is done, and a
  short line on the screen. Per take: status, picture path, blank yes/no, crash yes/no (the game process
  ended by itself before `shot.py` closed it, at any step; `shot.py` then prints `game ended by itself before
  the take was done (exit code N)`), log counts (`<Error>`/`<Critical>` lines, `<Warning>` lines,
  `Fault: exception` lines, and `late_results`: the author's fix A timeouts, late query results dropped after its 50 ms limit; 0 where the build has no fix A), the new engine's skip and fail counters (left out when the game does not report
  them; the normal renderer reports none), peak GTT (empty where the guard is not active). With 2 or more good takes: `noise`, take 1 against
  take 2 of the same renderer (mean, share of pixels above 8, 16, 32, largest; the same numbers as `compare.py`).
- Resumable: a scene with a result line is not run again. Takes that ended (their line is in
  `OUT/STAGE__SCENE/vkbV_shot.txt`, the output of `shot.py`) count; a take cut off by a stop is left and a new
  one is made. Run the same command again to go on.
- It stops (resume later with the same command) on Ctrl+C or SIGTERM (the running take is ended cleanly and
  the save is put back), when `shot.py` cannot run at all (the game is still running, a save backup is left,
  the display is in use), and when the GPU memory guard fired. A failed take of a scene does not stop it and is
  not taken again on a resume: it is a result (its status is in the line).
  A guard stop leaves the scene without a result line, and its guard take does not count, so a resume runs
  the scene again (raise `SHOT_GTT_LIMIT_GB` first if it really needs more; never `0`).
- No limits are applied: it records, it does not judge clean or not clean (issue 9).

Example, the answer key (normal renderer, 2 takes per scene):

```
nohup python3 sweep.py ~/sweep/answer-key 0 2 > ~/sweep/answer-key/sweep.out 2>&1 &
```

## compare.py

Prints the mean absolute difference per channel (0..255), the share of pixels whose largest channel
difference is above 8, 16 and 32, and the largest difference. With a third path it writes a difference
picture (4x brighter). It refuses a blank picture (exit code 2), so a black screen is never compared.
No clean / not clean limits are applied here: those are the owner's call (issue 9). The blank limits (8 and 99.5%) only decide whether a picture can be compared at all.

## detail.py: lost or added faint detail (issue 54, a proposal)

`compare.py` only sees pixels that differ by more than 8/16/32 levels. A faint detail that goes missing on a
still surface (carved lines on a wall, under 10 levels) never reaches those limits. `detail.py` is a second,
separate measure; it does not touch `compare.py` or any limit (the limits are the owner's, issue 9). It is not
called by `sweep.py` or anything else: off costs nothing, and it has no switch because nothing runs it.

```
/home/runner/diag/venv/bin/python detail.py NORMAL1.png NORMAL2.png NEW1.png [NEW2.png ...] [--map OUT.png]
/home/runner/diag/venv/bin/python detail.py --scene-dir FOLDER [--map OUT.png]   # vkb0_take1/2 + vkb1_take1/2
```

It needs numpy and Pillow (the box's `diag/venv` has both). Per tile of 64x64 pixels it takes the "detail" =
standard deviation of (grey picture minus a copy blurred with sigma 4). The detail of the new picture is divided
by that of the normal renderer. The normal renderer's own two takes give the self spread of every tile (mist,
water and things that move change between takes, so those tiles get a wider allowance by themselves).
A tile whose coarse brightness (blur of about 12 pixels) also differs by more than 4 levels (or 3 x the normal
self difference) is a moved thing (a door, a shadow, a creature, water rings, a video) and is left out: those are
for `compare.py`. A tile is off when its ratio differs by more than max(20%, 3 x self spread), it holds real detail
(at least 0.8 grey levels in the normal pictures), and every new-engine take agrees. At least 10 touching tiles
(8 neighbours) make the scene `LOST` (less detail), `ADDED` (more) or `LOST+ADDED` (both kinds of group; nothing
is hidden). When no group is found and more than half of the tiles with detail are left out as moved (or no tile has detail),
the verdict is `UNJUDGED`, never `OK`. A blank picture or a size difference is refused (exit 2). The strip at the right and bottom edge that does
not fill a whole tile is not judged. The numbers can be changed with `DETAIL_MARGIN`, `DETAIL_SPREAD_K`,
`DETAIL_MIN`, `DETAIL_ABS_MIN`, `DETAIL_LOW_MAX`, `DETAIL_FLAG_TILES`. A tile also needs an absolute change of its detail of at least 0.6 grey levels (`DETAIL_ABS_MIN`), so faint differences in dark areas that cannot be seen are not flagged. A scene on the confirmed list of `log-only.txt` gets `detail LOGONLY` (with `--scene-dir`, the folder name STAGE__SCENE is read) and no picture verdict. `--map` writes the new picture with the off tiles tinted:
red = lost, blue = added. The numbers were set on pictures of this box only (AMD Linux): untested elsewhere.

## Log only group and the log verdict (verdict.py)

`log-only.txt` lists scenes that are left out of the PICTURE comparison (cutscenes and the like): `STATUS STAGE
SCENE REASON`. `STATUS` is `proposed` or `confirmed`. Only the owner confirms (an issue); the tools honour only
`confirmed` entries, a `proposed` scene is judged by picture as before. A scene without a usable normal-renderer
picture (fewer than 2 good takes) is log only by itself.

Every scene gets a log verdict, next to the picture verdict (log only scenes get nothing else): `ran` (the photo
moment was reached, the game did not end by itself), `frames` (the game window was captured; a flat picture fails
only where the normal renderer's is not flat), `crash` (no more `Fault: exception` lines than the normal
renderer's log of that scene), `lines` (no `<Error>`/`<Critical>`/`<Warning>` line kind that the normal renderer's
log of that scene does not have; numbers and addresses are blanked, so one kind counts once), `skips` (new engine:
all skip/fail counters 0). No reference log: `lines` is not compared and says so.

`sweep.py ... --reference DIR` writes `group`, `group_reason` and `log_verdict` into every result line (DIR = the
normal renderer's sweep). `python3 verdict.py RESULTS.jsonl [--reference DIR]` prints them for a finished sweep
with the count per group. Nothing in the game or the engine changes.

## The noise mask (noisemask.py, noise-ignore.txt)

Some scenes differ between two takes of the NORMAL renderer (boy in another place or frame, drifting mist, grass in
the wind, flames, particles): the photo is not the same moment. `noise-ignore.txt` lists, per scene, the part of
the picture that the picture check leaves out. One rule for every cause: a pixel counts only where the takes of
the normal renderer agree with each other (no two differ by more than 16), the left-out area grown by 4 pixels
(`noisemask.py make A.png B.png [C.png ...] MASK.png`; the mask is made again from the good takes of the reference
run, it is not stored). Two takes catch only what moves between those two. An entry whose CAUSES field holds `takes=3` (issue 27) is
made from the first three good reference takes (the reference run needs `TAKES=3` for that scene; fewer takes give
`masked_error` in the result, not a silent skip). All other entries keep the first two takes, as measured.
`python3 compare.py A.png B.png --mask MASK.png` measures without the masked pixels and prints the share left out.

Same status rule as the log-only list: `proposed` or `confirmed`, only the owner confirms, the tools honour only
`confirmed`. A scene where more than 25% would have to be left out is on the log-only list instead.
`sweep.py` (new engine, with `--reference`) writes `picture`: take 1 against the normal renderer's take 1, the
whole picture (`all`) and, for a confirmed entry, without the mask (`masked`). Nothing in the game or the engine
changes.

### Confirmed entries (2026-11-18, owner, issue 27)

`log-only.txt`: 35 scenes `confirmed` on 2026-11-18 (later additions are listed in the file itself; 8 cutscenes, 6 endings, 15 too much moves or alive with action, 6 "need a look").
`noise-ignore.txt`: 56 scenes `confirmed`: the owner's list, and only where the retake (noise-126, two new normal takes
against the answer-key take, outside the mask) stays within the limit. 39 entries stay `proposed` (full picture check),
(not `s02_01_Care_Step1_001`: the owner put it on the log-only list, event-driven scene, picture not comparable between takes; issue 27). Scenes still judged by the whole picture: everything not on a confirmed line.

### 3-photo masks (issue 27, owner decision 12:46)

For the 38 scenes whose retake did not agree with the 2-photo mask: mask from answer key 1+2 and retake 1,
measured on retake 2 against each of the three, outside the mask (no game run: the four existing normal photos).
13 scenes come within the limit (`noise-ignore.txt`, still `proposed`, new share in the line). 23 still fail or
would need more than 25% left out: `log-only.txt`, `proposed`. `AT_BarrelBox_001` and
`ST_040_FallingFromSentinelTower` are `confirmed` log only (owner, comment 6979040549).
A confirmed entry with fewer good reference takes than it needs now gives `masked_error` (before: for one take the mask was skipped silently).

## Moving-things mask (issue 27, owner decisions 2026-11-18 and 2026-11-19)
`noisemask.make(pics, mask, moving=True)`: only differences above 48 (of 255) between the normal renderer's own photos count,
then what is thinner than 5 pixels is dropped (opening), then the usual growing by 4. Things that move (boy, grass, mist,
flames, hanging or loose objects) change by a lot; the shine of a still pot, wall or building changes by a little, so
still surfaces stay in the picture check (rule 20). An entry opts in with `moving` in CAUSES (`noisemask.is_moving`).

Applied: all 69 entries use it (`confirmed`, `moving`; 13 also `takes=3`). Average share left out 0.9% (was 3.6% with the
solid-blob rule, which the owner rejected on 2026-11-19 because it still hid pots, mirror frames and buildings).
Outside the mask the normal renderer still differs from itself a little (median 2.1% above 16, worst 7.9%), so 66 entries carry
`own-limit`: the picture limit is twice the scene's own noise (issue 9), not the fixed 1% / 0.5%; 3 are within the fixed
limit. No code in the sweep judges a picture against a limit yet, so `own-limit` is data for the report step.
No scene needs log only because of noise any more: the 15 scenes that the solid-blob rule had moved to `log-only.txt` are
back in the picture check. Switch: remove `moving` from an entry's CAUSES (2-photo mask) or the whole line.

## No speed in the picture sweep (owner 2026-12-07)

The photo steps freeze the game, so the frame rate of a take runs at the frame cap and says nothing (the old
`fps` field of the result line was that number). The sweep has no FPS field and no speed column any more (speed.py was
removed). FPS per scene: `port/tools/scene-check`; routes: the bench.

## Total memory (issue 45, Steam Deck check)

The Steam Deck has one memory pool for the CPU and the GPU, so a take's memory is counted as one total: the highest one-second sum of GTT +
VRAM + RAM behind the game's memory file + anonymous RAM over the take (method: issue 45 entry of `docs/vkb-decisions.md` on the `vkb` branch).
`memsample.sh OUT [PID]` samples it once a second while the game runs (start it next to `shot.py`, with the shot.py PID);
`python3 -I memtable.py ROOT [--answer-key DIR]` makes the per-scene table from arm folders `normal`, `before`, `after`
(and `normal-after`) under ROOT, each with `STAGE__SCENE/mem-vkbV.txt` and the take. Both read only `/proc`, `/sys` and the
game's own outputs; the card is found by its GTT counters (`TLG_CARD=card1` picks another). Same build and settings for both
renderers; a scene fits when the new engine's total is not above the normal renderer's.

## Photo retry (issue 20)

Some scenes fault during the photo steps (after "shot photo on", within the settle wait). shot.py says
`crash during photo (before the picture)` for such a take; sweep.py then makes one more take, up to
`SWEEP_PHOTO_RETRIES` (default 2) per scene, while the scene has fewer good pictures than TAKES. Retry takes are marked
`retry` in the result line, and each take has `crash_phase` (`photo` or null).

## Windows

For a sweep of both engines on Windows set `SHOT_EXPOSURE_S=steady` and `SHOT_TRICO=away` in the shell first (both
engines, same run): see "Exposure settle" above. `steady` has not run on Windows yet (2026-12-09): look at
`exposure_settle` of the first scenes; if they say `timeout` or `unknown`, set `SHOT_EXPOSURE_S=4` instead.

The game is started from the install in `SHOT_INSTALL` (an unpacked release; `gate.py install` makes one from this
worktree's build). Its window must stay in front: a take whose window is behind another one stops with `not in front`.

On Windows without ImageMagick (`magick`), compare.py reads pictures with Pillow (the same 8-bit RGB pixels).
