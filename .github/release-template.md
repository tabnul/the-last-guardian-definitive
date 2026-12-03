{{CHANGES}}

## Download

- Windows 10/11 64-bit: `tlg-windows-x86_64.zip`
- Linux x86-64 (glibc 2.39+): `tlg-linux-x86_64.tar.gz`. Reports are welcome in
  [#1](https://github.com/{{REPO}}/issues/1).

Extract it, put `libSceNgs2.sprx` in `system_lib/`, start the launcher, pick your game folder and
press **Play**.

## What you need

- Your own dump of The Last Guardian with update 01.03, base game and update merged into one
  folder (about 25 GB). Supported discs:

  | Disc | Region |
  |---|---|
  | CUSA03627 | US |
  | CUSA03745 | EU |
  | CUSA04936 | Korea |
  | CUSA04943 | China |
  | CUSA04937 | Asia (accepted but untested: reports welcome) |

  The full file list: [game files](https://github.com/{{REPO}}/blob/{{TAG}}/docs/game-files.md).
- `libSceNgs2.sprx` from your own PS4 firmware, for audio.
- A Vulkan 1.3 graphics card with 8 GB of video memory or more. DLSS (DLAA and upscaling) needs an
  NVIDIA RTX card, FSR 4 a recent AMD card; FSR 3.1 runs on any card.

No game files are included.

Built from commit {{COMMIT}}.
