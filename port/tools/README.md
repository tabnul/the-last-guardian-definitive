# Tools

One tool per job. Look here before writing a script: if the job is in the table, use that tool.

Owner's rule (2026-12-28): no new screenshot tool is created or introduced without the owner's specific permission; that covers every script, mode or test helper that makes, captures or compares pictures of the game.

| Job | The one tool | On Windows | What it does not do |
|---|---|---|---|
| Comparable pictures of a scene, between builds or engines | `vkb-sweep`: `shot.py` (one scene), `sweep.py` (a list), `gate.py` on top (pass or fail against a baseline) | In `port/tools/vkb-sweep`: `python gate.py install` after every build, `python gate.py baseline BASE --scenes fast --takes 3` once, then `python gate.py check BASE OUT`. For `shot.py` and `sweep.py` see its `README.md`; they need `SHOT_INSTALL`, the folder with `Play The Last Guardian.exe` | No speed (the game is nearly stopped), no movement, one moment per scene |
| Crashes, loading and FPS per scene | `scene-check` | In `port/tools/scene-check`: `python scene_check.py LABEL --install DIR` (`DIR`: the folder with `Play The Last Guardian.exe`), then `python report.py LABEL --base OTHER` | Its pictures are a quick look only: not comparable between runs |
| Start-up with a combination of settings | `startup-check` | In `port`: `py tools/startup-check/startup_check.py --short --out DIR` (`DIR`: outside the repository; without `--short` every line; `--list` only prints them) | No picture comparison, no speed, one scene only |
| Speed on a recorded route | the bench (private devkit) | not in this repository | No pictures to compare |
| Developer session: start with the debug server, look at counters and threads | `dev` | `port\tools\dev\play_start.ps1` (first copy `paths.example.json` to `paths.local.json`, see its `README.md`) | Gives no verdict; a number from it is not a test result |
| redraw one recorded frame without the game and compare it pixel for pixel with what the game drew; proves a code change did not alter drawing | `replay` (`tlg-replay`) | In `port`: `ninja -C out/gpu tlg-replay`, then `out/gpu/tlg-replay FILE.trace` (how to record the file: its `README.md`) | Looks, scenes and sweeps are judged only with `vkb-sweep`/`gate.py`; the replay tool is never used for that and never starts the game |
| Translate the game's shaders for the graphics card: one the store lacks, or the whole store ahead | `shader-build` (`tlg-shader-build`) | Built by `build.sh`; the launcher and the game start it by themselves | The game itself has no translator; this tool draws nothing |
| Make and check the shader list for "Build shaders ahead" | `shader-list` | Scripts in `port/tools/shader-list`; each says what it does at its top | No game code goes into the list |
| Check the source during the move to one engine (counts, hook table, folder rules, raw offsets, game calls) | `migration` | In `port`: `python tools/migration/boundaries.py` and the others, each says what it does at its top. | Never starts the game, compares no pictures; reads the source only |
| Take a RenderDoc capture of a frame and export from it | `vkb-rdoc` | Linux only | Gives no verdict |
| Draw the icons of the Fun move bar | `fun-icons` | See the script's top | Nothing to do with the running game |

## Rules

1. Never add a second tool for a job in the table, and do not port or copy one that works. Extend the listed tool.
2. On Windows the game window must be in front, or the game gets no input. The PC is in use during a run: nobody else can
   work on it, and only one run at a time.
3. Every script that starts the game must be on the approved list in `port/tests/test_game_launchers.py`, with its job.
   The test fails on a script that is not on it.
4. Every folder here has a row in the table, and no two rows have the same job (`port/tests/test_tool_decisions.py`).

## Files in this folder

- `press.sh`: sends buttons to a running game through the file `out/pad`.
- `fetch_fsr4_assets.sh`, `fetch_xess.sh`: fetch files for FSR 4 and XeSS.
- `fsr4_optimize.sh`, `fsr4_pass11_guard.pl`, `fsr4_post_lds.pl`, `Fsr4SpirvCrossFixes.pm`: make the
  faster FSR 4 shaders.
- `gpu_capabilities.c`, `music_tool.c`, `pad_tool.c`: sources of the launcher's small helper programs.
