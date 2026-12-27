# The picture gate: does Arico still draw the same picture after a code change?

`gate.py` takes pictures of a list of scenes with one build (the baseline), takes them again with a later build, and
says per scene clean, changed or failed. Both sides are Arico; Classic is not used. Windows only. It starts the game
through `shot.py`, with that script's recipe, and adds only the bookkeeping and the verdict.

## Commands

```
cd port/tools/vkb-sweep
python gate.py install                                   # after every build: packs port/out into the test install
python gate.py baseline BASE --scenes fast --takes 3     # once, with the build that is known to be good
python gate.py check BASE OUT                            # after a change: build, install, check
python gate.py score BASE OUT                            # the verdict again on pictures that exist, no game
```

- Build first: `TLG_PGO=off TLG_LTO=OFF bash build.sh` in `port`, then `gate.py install`. A run refuses to start when a
  source file is newer than the build, or the build is newer than the install (`--allow-stale` runs it anyway).
- `--scenes fast` is `gate-fast.txt` (25 scenes, every stage), `full` is the list of `sweep.py` (218 scenes), or a file
  with `STAGE SCENE` lines. `check` takes every scene of BASE unless told otherwise.
- `NAME=VALUE` after the folders sets a `TLG_` switch, for example `python gate.py check BASE OUT TLG_SHADOW_DISTANCE=10`.
- Exit code: 0 every scene clean, 1 a scene changed or failed (for `baseline`: a scene needs a look), 2 it could not run or
  is not complete.
- Stopped halfway: the same command goes on where it was. One folder holds one build with one set of switches; anything
  else is refused, so use a new folder after a rebuild. A check refuses a baseline that is not finished.
- Result: `OUT/summary.txt` (and `.json`), changed scenes as `baseline | new | difference 4x` in `OUT/sheets`.

## Clean, changed, failed

**clean**: the picture stays within what the scene changes by itself, and the log is clean.

**changed**: the picture differs. The picture is cut in 16 x 9 tiles. The noise of a tile is the largest change between
the baseline's own takes and inside their bursts of 3. A take differs when a tile, against the closest baseline take,

- has more pixels off by more than 16 (of 255) than the noise + 5% of the tile, and more than twice the noise; or
- moved in mean colour by more than the noise + 2 (of 255), and more than twice the noise; or
- changes inside its burst, while the game is paused, by more than the baseline + 5% and more than twice that.

A scene that differs is photographed up to two more times. It is `changed` when most takes differ. When only some do it
stays clean with a `LOOK` note: read those.

**failed**: any of these, whatever the picture looks like.

- the game crashed, ended, gave a flat picture or never came to the photo;
- the log does not show Arico, 3840x1600, DLAA and frame generation off, or the engine's own counters do not show DLAA
  running at that size without a fault;
- a hook is missing or failed, or a skip/fail counter of the engine is above 0;
- the log has a kind of error line that no baseline take of the scene has. A new kind of warning is only a note.

Judged **by the log only** (the summary says so and why): confirmed lines of `log-only.txt`, scenes with fewer than 2 good
baseline takes, and scenes whose own takes differ in more than 20% of the picture. `noise-ignore.txt` is not used here: its
masks were measured on the Linux box between Classic takes. The noise per tile takes its place, measured on this PC.

## What it does not see

- Only one moment per scene, with the game paused and Trico sent away. No movement, no Trico, no speed.
- A fault inside a tile that is restless by itself (grass, water, the boy). The summary counts tiles that are too restless.
- The top left 260 x 160 pixels, where the owner's hardware monitor writes over the game (`GATE_MASK=0x0` includes them).

## On this PC

- The game window must be in front for the whole take: do not use the PC during a run. A take that is not in front is
  tried again twice, then the run stops with exit code 2. The same command goes on later.
- One game at a time: the gate waits for `game.lock` (and `game.lock.d`) in `GATE_HOME`, or the file in `GATE_LOCK`, gives it up after
  about 11 minutes so that others get a turn, and closes only its own game.
- Fixed settings, written before every take to the install's own user folder: full screen, 3840x1600, DLAA, sound muted,
  HDR, frame generation and texture pack off, no frame limit. The player's settings and save are not touched.
- The install, the gate's own settings and the lock are in `GATE_HOME` (default: the folder `tlg-picture-gate` next to the
  checkout, shared by the worktrees there). Never in the repository; give BASE and OUT a place outside it too.
- A baseline belongs to one graphics driver and one DLSS file: the summary says when they differ. Take a new one then.
- A baseline made before the photo froze the game with its own pause (it used game speed 0.001) is refused: take a new one.
