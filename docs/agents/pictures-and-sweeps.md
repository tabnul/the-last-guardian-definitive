# Task guide: pictures and sweeps

Use this when a change could alter what the game shows, or when you must prove that it does not.

## One tool per job

The table in [port/tools/README.md](../../port/tools/README.md) names the one tool for every job.
Read it first. The rules that matter most:

- **Do not write a new tool that makes, captures or compares pictures of the game, and do not add a
  mode or helper that does.** That needs the owner's specific permission, asked for that one tool.
  A plan that was approved as a whole is not that permission.
- Do not copy or port a tool that works. Extend the listed one.
- Every script that starts the game is on the approved list in
  `port/tests/test_game_launchers.py`. A script that is not on it fails the tests.

## Which tool for which question

| Question | Tool | It does not show |
|---|---|---|
| Does scene X look the same on the old and the new build? | `port/tools/vkb-sweep` (`gate.py`, on top of `shot.py` and `sweep.py`) | Speed. Anything after the first seconds of a scene |
| Does every scene still load, and how fast is each? | `port/tools/scene-check` ([guide](scene-check.md)) | Pictures you can compare exactly |
| Does the game start with this combination of settings? | `port/tools/startup-check` | Pictures, speed |
| Did my change alter drawing below the game? | `port/tools/replay` | That old and new builds match: it redraws a frame the same build recorded. It is a quick alarm, not proof |

## Rules for a run

1. The game window must be in front and the screen on: the picture tool photographs the screen.
   Nobody can use that PC during a run, and only one run goes at a time.
2. Same conditions for both sides: resolution, anti-aliasing, HDR, frame generation, texture pack,
   frame rate limit. Only the change differs.
3. Start a fresh game for every scene and every take.
4. Look at the pictures yourself before you report. A number is not a look.
5. A single scene moves a few percent in speed between two runs of the same build. Judge the whole
   run.
6. Report what the run does not show, and name each scene by stage, start point and mission scene.

## What never leaves your machine

Recordings of a frame and pictures made from them hold the game's textures, meshes and shaders.
They are never committed and never attached to an issue or pull request. See
[what may not go into the repository](what-stays-out.md).
