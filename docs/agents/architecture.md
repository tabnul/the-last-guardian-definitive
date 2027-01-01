# Task guide: where a change belongs

Use this before you write code. Map the change onto the folders first, and say in the pull request
which folders it touches and why. A change that needs to break a folder rule is a design question:
ask first, do not add an exception yourself.

## First rule: only what this game uses

This is a port of one game, The Last Guardian. It is not a PS4 emulator. Before you add or keep a
PS4 library, function, switch, bundled library or tool, show that this game uses it (the game's import
list for the supported discs, a caller in our code, or a run). "A PS4 has it" is not a reason. What you
cannot prove either way goes on a short list for the owner. Credits and licence notices always stay.

## The folders

All paths are under `port/`.

| Folder | What lives there | May not contain |
|---|---|---|
| `arico/binding` | Everything we know about the game program: addresses of its functions and values, the layout of its records, the hook table (`data/*.hooks.json`), the helpers that read and write the game's memory | Vulkan |
| `arico/systems` | Game-side features and fixes: game time, frame rate corrections, animation, input-related hooks | Vulkan, headers of `device`, `tracker`, `vk` and `output`, game addresses, raw offsets |
| `arico/frame` | Building a frame from what the game hands over: passes, draw lists | Vulkan, game addresses, raw offsets |
| `arico/device` | Our version of the game's graphics device: what the game's calls mean, as our own data | Vulkan, game addresses |
| `arico/tracker` | Keeping track of resources and state between draws | binding headers, game addresses, raw offsets |
| `arico/vk` | Vulkan: pipelines, draws, memory, and our own pictures in place of the game's (texture pack, button pictures) | binding headers, PS4 format headers, game addresses |
| `arico/output` | The finished picture on its way to the screen: upscaling, frame generation, HDR, presenting | binding headers, headers of the code that drew the picture, game addresses |
| `arico/assets` | The built-in button pictures | headers of the code that draws, game addresses |
| `arico/formats` | Shared small types and formats | headers of any other renderer folder, game addresses |
| `arico/diag` | Switches, counters, logs, the debug server | game addresses, raw offsets |
| `platform` | What the renderer and the runtime share: files, threads, memory, the event queue, the switches; `platform/window` has the game window and its input, `platform/settings` the settings (`tlg.ini`) | any renderer header, game addresses, raw offsets |
| `ui` | The in-game menu and everything it draws: its texts, the key pictures, the trophies, the numbers in the corner | binding headers, game addresses, raw offsets |
| `app` | What ties the rest together and what the loader calls: the start (`tlggpu.cpp`, `tlggpu.h`), the changes to the game's Lua scripts, the check of the game code, the log, reading a `.zar` game image | binding headers, game addresses, raw offsets |
| `src` | The loader and the PS4 libraries the game asks for (C) | - |
| `tools/replay` | Redraws a recorded frame without the game | binding headers, game addresses, raw offsets |
| `tools/shader-build` | The shader translator. It is a tool; the game does not link it | - |

## The order of the layers

A file may include its own layer and the ones below it. Low to high:

| Layer | What is in it |
|---|---|
| platform | `platform`: the lowest, nothing of the renderer, `ui`, `app` or `src` |
| formats | `arico/formats` |
| binding | `arico/binding`: facts about the game only, so not `hook_lookup.cpp` |
| device | `arico/device`: what the game's calls mean, without Vulkan; and the files of `arico/tracker` without Vulkan |
| systems, frame | `arico/systems` and `arico/frame`, one level: they may use `device`, not `vk` (the table above is stricter for `systems`) |
| assets | `arico/assets`: may use `formats` and `platform` only |
| vk | `arico/vk`; and `native_vkb.*` and `native_vkb_stream.*` of `arico/tracker` |
| output | `arico/output` |
| ui | `ui`: may use the renderer; nothing of the renderer includes it (only `arico/diag` may) |
| wiring | What ties the layers together: `app`, `hook_lookup.cpp`, the hook entries in `arico/device` (`draw_entries`, `map_entries`, `copy_entries`, `fence_entries`, `resource_entries`, `native_device.cpp`) |
| loader | `src`, the program that starts it all |

Beside the order: `arico/diag` may look into every layer and every layer may use its switches, logs
and counters; `tools/replay` may use `formats`, `device`, `vk`, `output`, `platform` and
`tools/shader-build`; the settings header `platform/settings/tlg_settings.h` is allowed everywhere.

**Five includes still go up**, kept because every other way would cost time per draw: the generated draw
code of `frame` uses `draw_entries.h` (3), and `draw_hooks.cpp` uses two headers of `vk` (2). They are
listed in `tools/migration/boundaries.txt`. That list may only get shorter: the check refuses a new
include that goes up, and a line whose include is gone. After you removed one, run
`python tools/migration/boundaries.py --lower`. Do not take a listed include as an example to follow.

## The two plug-in points

A feature in `output` (upscaling, frame generation, low latency) works in the middle of what `vk`
does. So that `vk` does not have to know it, `vk` has two lists a feature can put itself in:

- **`arico/vk/pass_listener.h`**: around a draw or a dispatch of the game. A listener names the
  shaders whose draws it wants (`WantsDraw`), and is then called before the draw's render pass,
  inside it, and after the draw. It can leave the draw out and do something else instead. For a
  dispatch it is called when the game makes it (to note the frame's values) and again just before it
  is recorded.
- **`arico/vk/device_extension_hook.h`**: around making the Vulkan device. A hook adds the
  extensions and device features its feature needs, hears when it cannot have them, and is called
  when the device is ready and before it goes.

To add one: derive from `PassListener` or `DeviceExtensionHook` in `output`, with a name and an order
number (lower comes first, equal numbers go by name), make one object that lives until the process
ends, and register it in `RegisterRenderFeatures` in `app/tlggpu.cpp`. That function runs once,
before the Vulkan instance is made; registering later is not allowed, because the lists have no lock.
The two headers say which thread makes each call and what a listener must leave as it was.

Registered as device extension hooks (`arico/output/device_hooks.cpp`), in the order they are called:

| Order | Name | What for |
| --- | --- | --- |
| 0 | FSR | says that a model runs in compute shaders (`RunsModelShaders`): FSR 4 |
| 10 | DLSS | instance and device extensions, starts DLSS |
| 20 | Reflex | device extensions, the present id feature, starts Reflex |
| 30 | XeSS | instance and device extensions, device features, starts XeSS |

Registered as pass listener (`arico/output/aa_hooks.cpp`): one, "Antialiasing" (order 0), for DLSS, XeSS,
FSR and TAA together, because one of them is chosen per frame behind it. It notes the motion pass's
images, puts the upscaler in the place of the game's enlarge draw, clears the game's own antialiasing,
hands the finished picture to frame generation, and runs in front of the combine dispatch.

The antialiasing's own code is `arico/output/native_vkb_aa.cpp` (which technique runs, the hand-over to
the next one when it fails, the sampler settings, the images they share) with one file beside it per part: `_dlss`, `_xess`,
`_fsr` (3.1 and 4), `_taa_smaa`, `_jitter` (the picture shift), `_hdr` (the HDR
output) and `_fg_inputs` (what frame generation reads). They share `native_vkb_aa_session.h`; everyone
else includes `native_vkb_aa.h`.

### Questions and small calls

A question is not an event, so it has no place in those two lists. For a question the lower layer owns
a small interface with an answer for "nobody is there", and one object above fills it in. They are set
in `RegisterRenderFeatures` too:

| Interface | Asked for | Filled in by |
| --- | --- | --- |
| `SceneRules` (`arico/vk/scene_rules.h`) | whether antialiasing is on, the sampler settings, the picture shift of a draw, the game's own antialiasing, which image holds the motion (and that it was drawn to) | `aa_hooks.cpp` |
| `HdrPicture` (same header) | the enlarged picture for the HDR output pass, the full-size targets for the interface | `aa_hooks.cpp` |
| `StartCall` (`arico/vk/feature_calls.h`, a list) | nothing: called once when the renderer can take work | "Antialiasing" (order 0) |
| `ReportPart` (same header, a list) | a part of the debug report | "aa" (0), "postfx" (10) |
| `SetSubmitIdSource` (same header) | the low-latency id of work that is sent to the card | Reflex |
| `FrameMarkers` (`arico/device/frame_features.h`) | nothing: told the start and end of a tick, when its frame data is filled and when the render thread starts on it. The start may wait | Reflex, `frame_hooks.cpp` |
| `FrameRules` (same header) | whether the main camera is wanted (`view_camera.cpp` reads it), the frame a pass worker draws for, the motion blur's length | antialiasing and frame generation, `frame_hooks.cpp` |
| `FrameStream` (`arico/device/frame_stream.h`) | a place in the recorded work for a pass that another thread draws, the end of a batch of draws, waiting until all is recorded | `vk` itself, `arico/vk/frame_stream_calls.cpp` |
| `GameScreen` (`arico/device/game_screen.h`) | shows a display buffer when the work before it has ended, or once more; the word that tells whether a buffer waits | the screen, `arico/output/screen.cpp` |
| `AtEachFrame` (`arico/device/graphics_driver.h`, one function) | nothing: told of every frame the game submits | the note of the game's clock, `arico/systems/native_game_time.cpp` |
| `MenuLayer` (`arico/output/menu_layer.h`) | whether the menu is open, to draw it into the picture, to show a message; told of every present and when the Vulkan device comes and goes | the menu, `ui/plug_in.cpp` |
| `KeyPictures` (`arico/vk/key_pictures.h`) | the pictures of the player's own keys that replace the pad's buttons | `ui/plug_in.cpp` |

Without them the game's picture stays as it is. The tool that draws a recorded frame again sets nothing:
what the antialiasing decided comes from the recorded frame (`arico/vk/vk_decisions.h`).

The other way round, `output` asks about the work of the frame through `arico/vk/frame_work.h`, and the menu
reads how far the building of shaders is in `arico/vk/shader_build_progress.h`.

The window (`platform/window/sdl_window.h`) has one of these too, `WindowListener`: it hears the keys for the menu
and the developer keys. It is not set in `RegisterRenderFeatures` but handed to the window when that is made,
because the window's thread runs before.

## Three rules that catch most mistakes

1. **A game address appears only in `arico/binding`.** Everywhere else, use the name the binding
   gives it. The same goes for raw offsets into the game's records: add a field to the record's
   header in `binding` and use the field.
2. **No Vulkan names in `arico/binding`, `arico/systems`, `arico/frame` and `arico/device`.** Types
   count too. Vulkan work belongs in `arico/vk` and `arico/output`.
3. **Names are our own words.** Describe what a function or value does. A name made up from a game
   address (by an analysis tool or by hand, a jump label or the name of a hook too) is refused by a
   check.

## The shader translator stays a tool

`tools/shader-build/shader_recompiler` is code of a PS4 emulator that translates the game's shaders to Vulkan.
The game does not link it, and no file of the renderer includes its headers. Use our
own instead: Vulkan and the device in `arico/vk`, what the game's calls and a shader stage mean in
`arico/device`, the console's data layouts in `arico/formats`. `python tools/migration/copy_includes.py`
refuses an include of the translator; the list of exceptions (`copy_includes.txt`) is empty and stays so.

## The checks

Run them from `port/` before a pull request; each script says more at its top. Each one ends with exit
code 1 when it refuses something. GitHub runs all six on every pull request to `integration` (the check
"Architecture"), and the Python tests run them again after the merge.

**The lists of exceptions only get shorter.** On a pull request `boundaries.txt`, `copy_includes.txt` and
`raw_offsets.txt` are compared with those of `integration`: an added line or a raised number is refused,
also for new code and for a file that moved. Solve it in the code: name the field, or put the code in the folder
where it belongs. To see it beforehand, run those three with `--since origin/integration`, on a branch
that is up to date with it. A pull request that changes the scripts or a committed list under `tests/data`
gets a warning, so that the reviewer looks at it.

**The rules of `integration` count, not your own.** GitHub runs the scripts twice on your code: yours, and those
of `integration`. Does a rule really have to change? Do that in a pull request of its own, and merge it first.

**New code goes where a rule looks.** C and C++ files are `.cpp`, `.c`, `.h`, `.hpp`, `.inl` or `.inc`, in a folder
that has a rule. Other kinds (`.cc`, `.hh`, `.S`) and new folders under `port/` are refused. The few files that
stand elsewhere are in `ELSEWHERE` in `boundaries.py`.

The scripts read text, they do not compile. They miss a game address written as a decimal number, a function of a
higher layer that you declare yourself instead of including its header, and a raw offset hidden behind a second
variable. Do not use those to get past a check; the reviewer looks for them.

| Check | What it refuses |
|---|---|
| `python tools/migration/boundaries.py` | A header or a Vulkan name or a game address in a folder that may not have it, and an include that goes up in the order of the layers. `boundaries.txt` lists what is still allowed; lines there only go, none come |
| `python tools/migration/copy_includes.py` | An include of the shader translator's code in the renderer |
| `python tools/migration/raw_offsets.py` | A raw offset into game memory outside `binding` |
| `python tools/migration/guards.py` | A fix that sits in game code our hooks now skip, and made-up names |
| `python tools/migration/game_calls.py` | A call into the game with a changed number of arguments |
| `python tools/migration/hook_table.py` | A hook whose address, mode, handler or expected bytes differ from the committed baseline |

Several of them have a committed baseline under `tests/data`. Write a baseline again (`--write`)
only after a change you made on purpose, and say so in the pull request.

## What this guide does not do

It tells you where code goes. It does not tell you whether the change is a good design or whether
it works: that takes the build, the tests and a look at the running game
([build and check](build-and-check.md), [pictures and sweeps](pictures-and-sweeps.md)).
