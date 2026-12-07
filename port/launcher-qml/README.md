# The new launcher (PySide6 + QML)

A small launcher with the game settings only: display, resolution, frame rate, anti-aliasing, language, an Advanced settings
page and the developer tools behind a switch. Tricks and cheats belong in an in-game overlay, not here. It replaces the look of the
Tk launcher (`port/launcher/tlg_launcher.py`), not its logic: every setting, the start steps and Play go through the port's own
`launcher/tlg_run.py`, so both launchers read and write the same `settings.json` and `tlg.ini` and can be used side by side.

## Run and build (Windows)

```
python -m venv .venv
.venv\Scripts\python -m pip install -r requirements.txt
run.cmd          # from source
build.cmd        # dist\The Last Guardian\The Last Guardian.exe (PyInstaller, launcher.spec)
```

The exe from `build.cmd` is a **test build**: it loads the port's Python (`launcher/`, `scripts/`) from the port folder above it
at run time and runs the preparation scripts itself (`<exe> script.py`), so it only works inside this checkout.

## In the release package (beta)

`packaging/*/package.sh` builds it as **"The Last Guardian (beta launcher)"** next to the Tk launcher: `packaging/launcher.spec`
(`TLG_SPEC_QML`) adds a second exe to the same PyInstaller folder, sharing `_internal`, with the port's Python frozen in. At the
package root (`out/` and `scripts/` beside it, `backend_paths.RELEASE`) tlg_run sees it as the packaged launcher, and it takes the
same roles as the Tk one: `--script <file>` (the preparation scripts), `--play` (the in-game restart and the Play shortcut) and
`--clear-shader-cache`. The Tk launcher stays the main one until the beta has Benchmark, Report, the Controller page and the mods.
On Linux the CI installs Qt's xcb libraries (`libxcb-cursor0` and others) so PyInstaller can bundle them.

## No game art ships

The pictures are the player's own: when a game folder is set, `gameart.py` reads from `trico_boot.psarc` (once, ~7 s; read again
when the archive changes) into `art/` next to `settings.json`:

- the title logos `textures/ui/menu/title_logo_effect_en.gnf` / `title_logo_effect.gnf` (Japanese when the language is `ja`),
- the 65 loading engravings `textures/ui/loading/loading_NN.gnf` and each one's paper colour (its top-left pixel),
- the loading screen's vignette `textures/effects/holemask_op_cl.gnf` (one quarter, mirrored into the four corners: inferred).

Before a game folder is chosen the title is set in Cormorant Garamond (`fonts/`, SIL Open Font License, `fonts/OFL.txt`).

## The loading screen

`Main.qml` replays the game's own loading screen (overlay mode ContinueLoading, `OverlayScreen_TickBody` @0127f180 in the
1.03 eboot): the pictures in a shuffled order that never repeats the one on screen, each shown 8 - c s (c random in -1.5..1.5),
the next fading in over it linearly in 2 s while both keep moving. About half stand still; the others take one of six moves
(rotations of +-5 deg, zooms 1.3 -> 1.0, pans of +-250 px, a 10-20 deg tilt) driven by p = t / 8, with the constants from the code.
Whether the rotation pivots are measured from the centre or the corner is inferred.
