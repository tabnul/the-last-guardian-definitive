# Task guide: build and check

Use this before every pull request. A pull request is ready when all of the below is green on your
own machine. On a pull request to `integration` GitHub runs only the folder rules; the build and the tests
run there after the merge. What you did not run yourself, nobody ran before the merge.

## Build

From `port/`:

```
TLG_PGO=off TLG_LTO=OFF bash build.sh           # build
TLG_PGO=off TLG_LTO=OFF bash build.sh --test    # build and run the C/C++ tests
```

- On Windows, run it in an MSYS2 CLANG64 shell. On Linux, a normal shell.
- `TLG_PGO=off TLG_LTO=OFF` gives a quick development build. Leave both out only for a release
  build; speed numbers from a development build mean nothing.
- The build patches the submodule `port/gpu/third_party/fsr-vulkan`, so `git status` shows it as
  modified afterwards. Never commit that, and never use `git add -A`.

## Tests

From `port/`:

```
python -m unittest discover -s tests            # Python tests (on Windows set MSYS2_ROOT first)
python tools/migration/boundaries.py            # folder rules, order of the layers
python tools/migration/copy_includes.py         # no includes of the shader translator
python tools/migration/raw_offsets.py           # no raw offsets outside the binding folder
python tools/migration/guards.py                # fixes in game code our hooks skip, made-up names
python tools/migration/game_calls.py            # arguments of every call into the game
python tools/migration/hook_table.py            # every hook as committed
```

All C/C++ tests pass, the Python run ends with `OK`, and the six checks end with
exit code 0. Skipped Python tests are normal: some need Linux, some need game files.

## What green does not mean

The tests never start the game. A change to drawing, timing or a hook also needs a look at the
running game: see [pictures and sweeps](pictures-and-sweeps.md). Say in the pull request what you
ran and what you did not run. "Tests only, no game run" is a fine thing to write; leaving it out is
not.

## Before you open the pull request

- One cause, one branch, one pull request.
- Name every scene you tested exactly: stage, start point, mission scene.
- A fix that works around a fault instead of removing its cause: say so in the first line.
- No tool-added lines in commit messages or pull request texts (no "generated with", no co-author
  lines for an assistant).
