# Tools

One tool per job. Look here before writing a script: if the job is in the table, use that tool.

| Job | The one tool | On Windows | What it does not do |
|---|---|---|---|
| Comparable pictures of a scene, between builds or engines | `vkb-sweep`: `shot.py` (one scene), `sweep.py` (a list), `gate.py` on top (pass or fail against a baseline) | In `port/tools/vkb-sweep`: `python gate.py install` after every build, `python gate.py baseline BASE --scenes fast --takes 3` once, then `python gate.py check BASE OUT`. For `shot.py` and `sweep.py` see its `README.md`; they need `SHOT_INSTALL`, the folder with `Play The Last Guardian.exe` | No speed (the game is paused), no movement, one moment per scene |
| Crashes, loading and FPS per scene | `scene-check` | In `port/tools/scene-check`: `python scene_check.py LABEL --install DIR` (`DIR`: the folder with `Play The Last Guardian.exe`), then `python report.py LABEL --base OTHER` | Its pictures are a quick look only: not comparable between runs |
| Speed on a recorded route | the bench | not in this repository | No pictures to compare |
| Developer session: start with the debug server, look at counters and threads | `dev` | `port\tools\dev\play_start.ps1` (first copy `paths.example.json` to `paths.local.json`, see its `README.md`) | Gives no verdict; a number from it is not a test result |

## Rules

1. Never add a second tool for a job in the table, and do not port or copy one that works. Extend the listed tool.
2. On Windows the game window must be in front, or the game gets no input. The PC is in use during a run: nobody else can
   work on it, and only one run at a time.
3. Every script that starts the game must be on the approved list in `port/tests/test_game_launchers.py`, with its job.
   The test fails on a script that is not on it.

## The other folders

- `fsr4cap`: records what AMD's FSR 4.1.1 DLL does, and builds and checks the Vulkan files made from it (Linux).
- `fun-icons`: draws the icons of the Fun move bar.
- `jitter`: a developer session for hunting image faults of the DLAA jitter; starts the game with `start.cmd`.
- `shader-list`: makes and checks the shader list for "Build shaders ahead"; no game code goes into the list.
- `vkb-rdoc`: takes a RenderDoc capture of a frame and exports from it (Linux).

## Files in this folder

- `ab.sh`: switches a setting on and off in a running game and compares the mean FPS. For a quick look while developing.
- `press.sh`: sends buttons to a running game through the file `out/pad`.
- `tlg_frame_map.py`: finds the parts of a frame in a frame capture.
- `fetch_fsr4_assets.sh`, `fetch_xess.sh`: fetch files for FSR 4 and XeSS.
- `fsr4_optimize.sh`, `fsr4_verify.sh`, `fsr4_pass11_guard.pl`, `fsr4_post_lds.pl`, `Fsr4SpirvCrossFixes.pm`: make and test the
  faster FSR 4 shaders.
- `gpu_capabilities.c`, `music_tool.c`, `pad_tool.c`: sources of the launcher's small helper programs.
