<p align="center"><img src="docs/screenshots/hero.jpg" alt="Trico lifts the boy up from the collapsing bridge"></p>

<h1 align="center">The Last Guardian for PC<br><sub>The Definitive Edition</sub></h1>

<p align="center">
  <a href="https://github.com/tabnul/the-last-guardian-definitive/releases/latest"><img src="https://img.shields.io/github/v/release/tabnul/the-last-guardian-definitive?label=download&style=for-the-badge&color=d9a441" alt="Latest release"></a>
  <a href="https://discord.gg/pBWXCptNEU"><img src="https://img.shields.io/badge/discord-join%20us-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join our Discord"></a>
  <img src="https://img.shields.io/badge/platform-Windows%20%7C%20Linux-2f6f4f?style=for-the-badge" alt="Windows and Linux">
  <a href="#verified-on"><img src="https://img.shields.io/badge/steam%20deck-30%20FPS%20profile-1a7f64?style=for-the-badge&logo=steamdeck&logoColor=white" alt="Steam Deck: 30 FPS profile"></a>
  <a href="port/LICENSE"><img src="https://img.shields.io/badge/license-GPL--2.0-555?style=for-the-badge" alt="GPL-2.0"></a>
  <a href="https://playported.com/ports/1466-the-last-guardian/"><img src="https://playported.com/badge.svg" alt="Listed on PlayPorted"></a>
  <a href="https://recomplauncher.com/game/the-last-guardian-definitive"><img src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" alt="Get it on RecompLauncher" height="28"></a>
</p>

<p align="center"><i>A fan project, by fans, for fans.</i></p>

An unofficial native PC port of The Last Guardian (PS4) for Windows and Linux. The game code runs
directly on your CPU, and the [Arico Engine](#the-arico-engine) by @thearturord hands the game's
drawing straight to your graphics card, without emulating the PS4's graphics chip. The port adds
DLSS and FSR, frame generation, ultrawide support, an optional texture pack, an in-game graphics menu
and a [photo mode](#photo-mode).
It also brings back many
things the developers cut or hid in the game's files, which you can't find in any other version:
see [Cut and hidden content](#cut-and-hidden-content) and the [full guide](docs/extras.md).

> **Work in progress:** we are bringing back much more that the developers cut, or that the game
> keeps locked behind its trophies. New finds arrive with each release.

> **Tested on Steam Deck:** every release is checked on a Steam Deck before it goes out, aimed at
> a steady 30 FPS. Pick **Steam Deck FSR 4** in the launcher's preset list.

> **Playable from start to end:** you can play the whole game through at any frame rate, up to
> 120 FPS and beyond.

No game files are included. You need your own copy, dumped from your own PS4.

**Contents:** [The Arico Engine](#the-arico-engine) · [Features](#features) · [Get started](#get-started) · [Graphics](#graphics) · [Photo mode](#photo-mode) ·
[Cut and hidden content](#cut-and-hidden-content) · [Sound](#sound) · [Soundtrack](#soundtrack) ·
[Controllers and languages](#controllers-and-languages) · [For testers](#for-testers) ·
[Building](#building) · [Credits](#credits)

## The Arico Engine

<p align="center"><a href="docs/arico-engine.md"><img src="docs/screenshots/arico.jpg" alt="Trico in the armored helmet, horns glowing" width="480"></a></p>

The Arico Engine draws the game. It is our own translation layer, built by @thearturord for this one
game: it takes what the game wants to draw and hands it straight to your graphics card.

- **Made for this game.** Arico knows how The Last Guardian draws. It listens in at more
  than 500 places in the game, catches each drawing call where it is made, and passes it on in
  Vulkan, the language your graphics card understands.
- **Fast, on every PC.** With no emulated graphics chip in between, your processor is free for the
  game. The 10 heaviest scenes average 32.3 FPS on a Steam Deck with FSR 4.
- **The game as designed, at high frame rates.** Trico, the physics and the timers behave as they
  should at 60 FPS and beyond, not only at 30. See [High frame rates](#high-frame-rates).
- **Everything on board.** DLSS, FSR, XeSS, frame generation, HDR, ultrawide and texture packs all
  work on it.
- **Ready for more.** The engine draws every frame itself, so ray-traced shadows and real light
  shafts are now within reach.

> ### [Read more about the Arico Engine: how it works, the numbers and what comes next →](docs/arico-engine.md)

## Features

**Made by us, not in any version of the game:**

- **[Arico Engine](#the-arico-engine):** our own graphics engine, by @thearturord, made for this
  one game. Fast, true to the game at high frame rates, and built for the future.
- **[Photo mode](#photo-mode):** freeze the world, fly a free camera anywhere and save lossless
  PNG screenshots at full render resolution.
- **[Free camera, live world](#photo-mode):** unfreeze the world and keep the free camera. Watch
  events unfold from any angle you like, or play the game itself from that angle while the camera
  stays where you put it.
- **[ICO horns](docs/extras.md#made-for-ico-fans-ico-horns):** the Horned Apparel outfit finally gives the boy
  Ico's horns. Optional, off by default.
- **[Boy's look](docs/extras.md#the-boys-look):** *"Be among the chosen ones,"* the game tells
  you. Now you get to pick which one. Play as any of the village children, or as the tattoo boy.
  Off by default.
- **[Tattoos](docs/extras.md#the-boys-tattoos):** choose how the tattoos on the boy's skin look for
  the whole game: as in the story, none, full, full and glowing, or faded. Only his skin changes.
  Off by default.
- **[Foxtail toy](docs/extras.md#the-foxtail-toy):** the developers cut the boy's foxtail toy
  (nekojarashi, "cat teaser") before release. We remade it: the boy waves it, claps, and Trico
  pounces like a cat. Optional, off by default.
- **[Quit directly](#controllers-and-languages):** quit the game from anywhere with a controller
  combo or the keyboard, no menus. The game's pause menu shows the buttons.
- **[Hide button hints](#controllers-and-languages):** switch the game's button hint boxes off,
  for a clean screen. The tutorial still runs in the background, so nothing is skipped.
- **Trophies:** the game's trophies are unlocked as you play and saved next to your saves. The
  in-game menu's **Trophies** tab lists them, with your unlock dates and the icons from your own
  game files. A pop-up with our own chime is optional (off by default). Trophy names need your
  PS4 trophy key (32 hex digits) in the launcher or the menu; the port does not include it, so
  without the key the trophies are numbered.
- **[Restored trophy](docs/extras.md#restored-trophy-mischief):** a 25th trophy the developers cut
  before release, with their own rule: put three things on Trico while he sleeps. It sits in its
  own section and does not count toward the 24. Optional, off by default.
- **[Trust meter](docs/extras.md#trust-meter):** shows how much Trico trusts the boy, the game's
  own value that grows chapter by chapter. Bottom left, always or only in the pause menu. Optional,
  off by default.
- **[Trico Tricks](docs/extras.md#trico-tricks-make-trico-move):** 49 of Trico's own moves on a bar (**F12**) in coloured
  groups, with your own favourites, the poses of the game's press shots and E3 demos, and the
  throw-up animation the developers sealed.
- **[Soundtrack](#soundtrack):** a music player in the launcher with all 100 pieces of the game's
  music, from your own game files.
- **[Start at any point](#for-testers):** over 200 start points, from the first cave to the
  credits. Pick one on the launcher's **Start at…** page, or in game under Extras >
  *Jump to a place*. Your saves are copied first and put back afterwards.
- **[Texture pack generator](docs/texture-pack.md):** the game started out on PS3, and many of its
  textures look rough up close on a modern screen. Our
  [generator](https://github.com/tabnul/ps4-texturepack-generator) builds a 4x texture pack from
  your own copy, with more detail in stone, moss, wood and cloth. Optional, and you can switch
  it on and off while you play. New: the launcher can build it for you, with
  nothing to install.
- **[Realistic tree shade](#graphics):** the game lights its trees oddly. The inside of a
  crown is as bright as the outside, so the trees look flat and over-exposed, with no shade
  between the layers of leaves. This setting adds that shade, so the crowns get depth. Five
  levels, changed while you play. Optional, off by default.
- **Your own launcher background:** the launcher shows a picture from your game files. To use
  your own, open **Settings** and click **Background picture…** in the Launcher box, then pick a
  PNG or JPG. **Default picture** brings the game's picture back.
- **Benchmark tool:** the launcher's Debug > **Benchmark** tab runs a set of scenes and packs the
  results into one zip, so you can attach it when you report a performance problem.
- **[Controllers](#controllers-and-languages):** remap buttons, dead zones and trigger points,
  a stick drift check and your own button combos.

**Brought back from the game's files**, cut or hidden by the developers
([full guide](docs/extras.md)):

- **Trico's drool:** switched off just before release.
- **Trico's play:** Trico sniffs and paws at the boy. A sealed feature that works as originally
  intended, or on demand from Trico Tricks.
- **Extra Tricos:** up to 8 more next to the boy, the armoured one too.
- **Trico's size:** from half to twice his size.
- **Trico's coat:** thicker fur and feathers, up to 500%, for a fluffy Trico. Just for fun.
- **Trico's helmet:** the armour helmet, a broken one or the other Trico's mask, kept on for the
  whole story. Or no helmet at all.
- **Trico's eyes:** the hidden disco-eye effect, or any colour.
- **Trico's toilet:** he goes right away, in front of you.
- **All treasures:** unlocks every treasure (the boy's outfits, Trico's feathers) and the
  Treasures entry in the options menu, with the developers' own unlock. Off by default. It is
  stored in your save, so your saves are backed up before the first unlock. The
  [Fine Featherpainter](docs/extras.md#the-fine-featherpainter) treasure works too: keep spraying,
  the colour builds up slowly.
- **Cut narrator hints:** the 23 narrator hints the developers cut in September 2016. When you
  seem stuck, the narrator helps again, where they first placed his lines. Off by default: they
  give puzzle solutions away.
- **Developer tools:** their free camera, Tricopilot (self-driving Trico) and their QA menu with
  level select.

**Added by the port:**

- Windows and Linux builds
- DLSS, FSR 4, FSR 3.1 and XeSS anti-aliasing and upscaling, and DLSS or FSR frame generation
- Resolutions up to 4K, 21:9 and 32:9 ultrawide, or your own width and height, and 30, 60 or unlocked FPS
- An in-game settings menu (**Insert**, or **PC Settings** in the game's Options) with presets, shadows, field of view, effects, colour and HDR10
- Shader recipes against stutter
- [Made for high frame rates](#high-frame-rates): things the PS4 game counted per frame now follow real time
- 7.1 surround, output device choice and headphone surround
- [Xbox and keyboard/mouse button icons](#controllers-and-languages) in the game's button hints and
  Controls screen; keyboard hints show your own keys and switch with the device you used last
- Language packs for 14 languages
- [Packed game files](#get-started): play straight from one ZArchive `.zar` file
  and save about half the disk space (about 26 GB becomes about 12.5 GB)

## Get started

1. Download the latest build from [Releases](https://github.com/tabnul/the-last-guardian-definitive/releases).
2. Put the game files in one folder, with update 01.03, about 25 GB. Supported discs: CUSA03627
   (US), CUSA03745 (EU), CUSA04936 (Asia/Korea) and CUSA04937 (Asia).
   **Update 01.03 is required:** without it the game does not start (it shows a message saying so).
   The full list is in [docs/game-files.md](docs/game-files.md). How to dump your own copy:
   [Dumping your own copy](port/packaging/README-player.md#dumping-your-own-copy).
3. Start the launcher, pick the game folder and press **Play**.

**Updating:** click the "new release" line in the launcher and then **Install**, or extract the new release over your current folder. Saves and settings live in `user/`,
which the download does not contain, so they are kept. A clean install and more details:
[Updating to a new version](port/packaging/README-player.md#updating-to-a-new-version).

**"The game cannot start" / "install update 01.03"?** The port is made for the game code of
update 01.03 in `eboot.bin`. It checks the code itself, not the file hash, so any 1.03 dump works
(US or EU, PS4 or PS5 dump tool). Other game code (the base game alone, another update) cannot
work with the port's fixes, so the game refuses to start, also when it is started from another
launcher such as RecompLauncher. The usual cause is a folder where the update was not merged on
top of the base game. Dump the game again with update 01.03 and copy its `eboot.bin` over the old
one.

**Stuck at 30 FPS?** 60 FPS and Unlocked also need the exact bytes they change. When `eboot.bin`
was already changed by another patch or cheat, the game safely runs at 30 FPS and the launcher
shows a warning next to Play. Copy a clean 1.03 `eboot.bin` over it.

**Save half the disk space:** the port can play the game straight from one packed file. In the
launcher, under Game folder, press **Pack…** to turn the folder into a `.zar` file (about 26 GB
becomes about 12.5 GB, a few minutes), or **.zar…** to pick one you made before. Only the parts the
game asks for are unpacked, while it plays. Keep the folder until a first start works, then you can
delete it. The trade-off: unpacking while playing costs some CPU time, so loads can take a bit
longer and slower CPUs may see short hitches when the game streams new areas. If you have the
space, a plain folder is still the fastest choice.

You need a Vulkan 1.3 graphics card with at least 8 GB of video memory. DLSS needs an NVIDIA RTX
card, FSR 4 a recent card and XeSS a recent card on Windows (best on Intel Arc); FSR 3.1 runs on
any card.

**Error 4551 on Windows 11:** Smart App Control blocks programs without a digital signature, and
the port is not signed. Turn it off under Windows Security > App & browser control > Smart App
Control.

These are the keys and buttons as they come. The game's pause menu (Options) and the help panel in
photo mode show the buttons you have set; change them under Controls in the port's menu or on the
launcher's Controller page.

| Key | In game |
|---|---|
| Insert (R3 + L2) | The port's menu (also: PC Settings in the game's Options) |
| Ctrl+X (hold Share + Options 2 s) | Quit the game (settings and progress saved) |
| F9 (L3 + R3) | Photo mode |
| F8 | Switch between DLSS/FSR and the game's own anti-aliasing |
| F10 | FPS counter |
| F12 | Trico Tricks bar |
| Esc | Release the mouse |

## Graphics

Press **Insert** in game to change settings while you play, or pick **PC Settings** in the game's
own Options list (title screen and pause menu); the launcher has the same settings.

Each setting shows what the game originally used and what we recommend.

- **Resolution:** pick a size from the list, 21:9 and 32:9 included, or Custom to type your own
  width and height, for example for a phone or tablet you stream to (experimental). At 21:9 the menus
  and subtitles are laid out for the wider screen. At 32:9 some overlays and
  menus are still off.
- **Anti-aliasing and upscaling:** DLSS, FSR 4, FSR 3.1 or Intel XeSS, using the game's own
  motion vectors. XeSS (XeSS Native AA, or Quality to Performance) is Windows only: Intel ships it
  as a Windows library, so on Linux the choice is greyed out.
  The default renders at full size and replaces the game's SMAA, which removes most of the
  shimmer on feathers, grass and fences. Quality to Ultra Performance render lower for more FPS,
  while menus and subtitles stay sharp. **F8** switches back to the game's own AA to compare.
  See [port/docs/upscaling.md](port/docs/upscaling.md) and [docs/dlaa.md](docs/dlaa.md).
- **Frame generation:** DLSS (RTX 40 or newer) or FSR 3.1 (any card). It shows one generated frame
  between each pair of real ones, and works with any upscaler setting, the game's own (Built-in)
  included. It needs a game frame rate above 30, so it is off at 30 FPS. Off by default.
- **NVIDIA Reflex:** with or without frame generation, on NVIDIA cards (On, or On +
  Boost to keep the card's clock up). The game waits just long enough not to run ahead of the
  graphics card, so it answers your input sooner. Off by default, and always on while DLSS frame
  generation runs. In the launcher's Video page and the in-game menu; a change applies at once.
- **Frame rate:** 30 (as on PS4), 60 or unlocked. On an RTX 5090, unlocked runs at about 140-200 FPS.
  The frame rate limit in the port's menu caps it at 30, 60, 90, 120 or 240 (or Unlimited); 90 and
  up only matter in the unlocked mode. See [High frame rates](#high-frame-rates) for what the port
  corrects above 30 FPS.
- **Steam Deck:** the **Steam Deck FSR 4** entry in the launcher's preset list,
  next to Stock and Recommended. It sets
  1280x800 with Quality upscaling, a 30 FPS lock, no frame generation, lighter shadows,
  shadow timing and two Steam Deck debug flags. Ambient occlusion and the far landscape stay on.
  Picking another preset puts the flags back as they were. Every release is
  checked on a Steam Deck, aimed at a steady 30 FPS. Tell us how it runs.
- **Shader stutter:** shaders are prepared at start from shader recipes (from
  [bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) by @deadinside28), so new
  drivers and updates don't bring the stutter back. The port also comes with a shader list: on
  the first start it builds the shaders the game uses in the background, so even places you have
  never visited stutter less. The list holds only build recipes, no game code: the shaders are
  made from your own game files. Loading a stage waits until the build is done, so the first
  start takes a little longer. **Build shaders ahead** (in-game menu, Performance; launcher,
  Advanced settings) turns it off; on by default. When the game still has to build a shader
  the list lacks, it writes one line "Shader recipe (not in list)" into its log (build settings
  only, no game code): posting such a log in an issue helps make the list complete.
- **Wind and grass:** wind, grass and Trico's feathers move as on the PS4 at every frame rate.
  Grass that the game moved only every 4th frame now moves every frame, which stops the flicker.
- **Realistic tree shade (only in the port):** in the stock game the tree crowns look flat and
  too bright. The light inside a crown is as strong as outside it, so there is no shadow between
  the layers of leaves. This setting darkens the light inside the crowns, so they get depth. Five
  levels, Off to Extreme, and it changes while you play (Extras page). Off by default. Off (left)
  and Medium (right), full screenshots: [off](docs/screenshots/LEAF_OFF.png) ·
  [medium](docs/screenshots/LEAF_MEDIUM.png)

  <img src="docs/screenshots/crops/LEAF_TREE_PAIR.png" alt="tree crown, tree shade off on the left and medium on the right">
- **Texture pack (optional):** [ps4-texturepack-generator](https://github.com/tabnul/ps4-texturepack-generator)
  makes a 4x texture pack from your own copy. It can be switched on and off while you play.
  *Image* > *Texture pack* > *Build a texture pack…* in the launcher downloads
  a ready-made kit for NVIDIA, AMD or CPU, on Windows and Linux, and builds the pack
  for you. For now it upscales every texture, which needs about 160 GB free while building and
  80 GB for the pack; a lighter build is planned in
  [issue #43](https://github.com/tabnul/the-last-guardian-definitive/issues/43). See
  [docs/texture-pack.md](docs/texture-pack.md).

The in-game menu also has:

| | |
|---|---|
| Presets | Stock, Recommended (default) and your own, shareable as a `.json` file |
| Shadows | Low (1024), Medium (2048, default) or High (4096) |
| Camera | Field of view from 50 to 110 degrees |
| Effects | Ambient occlusion, bloom, reflections, motion blur, vignette, sharpening, fog |
| Textures | LOD bias, anisotropic filtering up to 16x |
| Colour | Brightness, contrast, saturation, gamma, HDR10 |
| Menu buttons | [Cross or Circle to confirm](docs/menu-buttons.md) |
| Japanese text | EU CUSA03745 1.03 only, see [docs/japanese.md](docs/japanese.md) |

Settings that made no visible difference were left out; see
[docs/graphics-investigation.md](docs/graphics-investigation.md).

### High frame rates

The PS4 game counts many things per frame, so above 30 FPS they ran too fast or went wrong. The
port corrects the ones below for the real frame time, so they play as on the PS4 at any frame
rate. At a steady 30 FPS nothing is changed.

- **Wind and nature:** plants, ivy and leaves in the wind, gusts, grass, Trico's feathers,
  particles in the wind, light shafts and fog, water ripples, and how fast surfaces get wet and dry.
- **Soldiers:** a soldier hit by Trico is thrown as hard as on the PS4, not two to four times as hard.
- **Trico:** how often he plans his way, where his feet hold on, his wings, and his turns on narrow
  beams.
- **The boy:** how long a button or the stick must be held, and crouching through low gaps.
- **Timing of events:** timers in the stages, hints, music and sound cues, breakable objects, and
  how fast the dark dome in the Sentinel Tower heals.
- **Slow motion:** the jump to Trico's tail at the falling bridge and the collapsing bridge play in
  slow motion at your frame rate, without freezing like it does on the PS5.

### Verified on

| Graphics card | System | Settings | FPS |
|---|---|---|---|
| RTX 5090 | CachyOS, Windows 11 | 3840x1600, DLAA | 140-200 |
| RTX 4090 | Windows | 4K | mostly above 130 * |
| RX 9070 XT | SteamOS, Windows 11 | | 80-140 * |
| RX 9060 XT | SteamOS, Windows 11 | 1920x1080, FSR 4 AA | 80-140 * |
| RX 6600 | SteamOS | 1920x1080, FSR 3.1 AA, 60 FPS cap | mostly 60 |
| RX 580 | Windows | 1920x1080 | steady 30 (capped) in the starting area; not measured further |
| Steam Deck | SteamOS | Steam Deck FSR 4 entry (1280x800, Quality upscaling) | 30 (capped) in most scenes; the heaviest can dip just below |

\* Estimate: measured on an older version, plus the roughly 33% that the port has gained since.

<details>
<summary>Screenshots: stock vs the port</summary>

Both at 3840x1600, first with the game's own settings, then with the port's defaults. Click for
the full screenshot. Most of the difference is in motion (less shimmer), which a still can't show.

*Trico's face:*

[<img src="docs/screenshots/crops/TRICO_FACE_STOCK.jpg" alt="Trico's face, stock">](docs/screenshots/TRICO_STOCK.png)
[<img src="docs/screenshots/crops/TRICO_FACE_AFTER.jpg" alt="Trico's face, modded">](docs/screenshots/TRICO_AFTER.png)

*Cave courtyard, grass and the boy* ([stock](docs/screenshots/CAVE_STOCK.png) · [modded](docs/screenshots/CAVE_AFTER.png)):

[<img src="docs/screenshots/crops/CAVE2_GRASS_STOCK.jpg" alt="grass and the boy, stock">](docs/screenshots/CAVE2_STOCK.png)
[<img src="docs/screenshots/crops/CAVE2_GRASS_AFTER.jpg" alt="grass and the boy, modded">](docs/screenshots/CAVE2_AFTER.png)

*Texture pack, stone slab and moss, original then with the pack:*

[<img src="docs/screenshots/crops/TEXTURE_CLIFF_STOCK.jpg" alt="stone slab, original textures">](docs/screenshots/TEXTURE_STOCK.png)
[<img src="docs/screenshots/crops/TEXTURE_CLIFF_AFTER.jpg" alt="stone slab, with the texture pack">](docs/screenshots/TEXTURE_AFTER.png)

[<img src="docs/screenshots/crops/TEXTURE_ROCK_STOCK.jpg" alt="moss and rock, original textures">](docs/screenshots/TEXTURE_STOCK.png)
[<img src="docs/screenshots/crops/TEXTURE_ROCK_AFTER.jpg" alt="moss and rock, with the texture pack">](docs/screenshots/TEXTURE_AFTER.png)

</details>

## Photo mode

**Capture the moments that matter most.** Stop time, then circle the camera all the way around
Trico and the boy to find your angle, and keep the shot forever.

The original game has no photo mode. The port adds one. The world stops, and you fly a free camera
anywhere you like: around Trico, high above the gorge, right up to the boy's face. Then you save
the picture.

- **Start and stop:** with the photo mode buttons (see the table under [Get started](#get-started)),
  or **Photo mode** in the in-game menu (Extras tab).
- **The buttons are on screen:** a help panel lists every photo mode button as you have it set.
  All of them can be changed under Controls in the port's menu or in the launcher.
- **Fly:** move, look around, go up and down, faster or slower.
- **Watch the world move:** ever wanted to see events happen from a completely different angle?
  Unfreeze the world and it runs on while you keep flying the camera. Follow a chase from above,
  or watch Trico from the far side of the room. Freeze it again whenever you like.
- **Play under the photo camera:** with the world running, hand the sticks back to the boy and
  play on while the camera stays where you put it. Switch back to fly the camera.
- **Save a picture:** with the save button or **Print Screen**. It is saved as a lossless PNG at
  the full render resolution in `user/screenshots`. The button help on screen is not in the picture.
- **HDR and normal, both:** with HDR on, every photo is saved twice. A normal picture that looks
  right on any screen and is easy to share, and an HDR picture (name ending in `-hdr.png`) that
  keeps the full brightness for HDR screens. Chrome and Edge show it in HDR. You can switch the
  HDR picture off in the in-game menu (Extras tab) or in the launcher.

<p align="center"><a href="docs/extras.md#photo-mode"><img src="docs/screenshots/extras/photo-mode-bridge.jpg" alt="Photo mode: Trico reaches down to the boy on a broken bridge, with the button hints on screen"></a></p>

<p align="center"><sub><i>Trico saving the day in the famous collapsing bridge scene. Normally only shown in first person, now it can be seen from all angles.</i></sub></p>

## Cut and hidden content

The game's scripts still contain things the developers built and then switched off or kept for
themselves. The port turns them back on, and adds a few of its own. You find them in the in-game
menu (**Insert**, or **PC Settings** in the game's Options), on the **Extras** and **Trico Tricks**
tabs. A few highlights:

> ### [📖 Read the extras guide: every find, with pictures, the story behind it and how to use it →](docs/extras.md)

**[Trico's drool](docs/extras.md#tricos-drool):** switched off just before release, with a note
still in the script: *"We've been asked to get rid of the drool for now."* Now it's back.

<p align="center"><a href="docs/extras.md#tricos-drool"><img src="docs/screenshots/extras/drool.jpg" width="49%" alt="Trico drooling"></a> <a href="docs/extras.md#tricos-drool"><img src="docs/screenshots/extras/drool2.jpg" width="49%" alt="Trico drooling, close up"></a></p>

**[ICO horns](docs/extras.md#made-for-ico-fans-ico-horns), only in the port:** the Horned Apparel
outfit finally gives the boy Ico's horns.

<p align="center"><a href="docs/extras.md#made-for-ico-fans-ico-horns"><img src="docs/screenshots/extras/outfits.jpg" width="100%" alt="The boy in Enduring Attire, Homecoming, Warrior, Horned Apparel, and Horned Apparel with ICO horns, and from behind with the Featherpainter idol"></a></p>

**[Boy's look](docs/extras.md#the-boys-look):** *"Be among the chosen ones,"* the game tells you.
Now you get to pick which one: any of the village children, or the tattoo boy.

<p align="center"><a href="docs/extras.md#the-boys-look"><img src="docs/screenshots/extras/boy-looks.jpg" width="100%" alt="The boy, the ten village children and the tattoo boy, all standing on the garden terrace"></a></p>

**[Foxtail toy](docs/extras.md#the-foxtail-toy), only in the port:** the developers cut the boy's
cat teaser. We remade it: the boy waves it, and Trico pounces like a cat.

<p align="center"><a href="https://youtu.be/uQKJ5CMcbLg"><img src="docs/screenshots/extras/foxtail-video.jpg" width="100%" alt="Video: Trico pounces at the foxtail toy the boy holds out"></a></p>

<p align="center">▶️ <a href="https://youtu.be/uQKJ5CMcbLg"><b>Watch the video:</b> the foxtail toy and Trico's pounce</a></p>

**[Trico Tricks](docs/extras.md#trico-tricks-make-trico-move), extra Tricos, Trico's size and
coat:**

<table>
  <tr>
    <td><a href="docs/extras.md#extra-tricos"><img src="docs/screenshots/extras/free-camera.jpg" alt="A crowd of Tricos"></a></td>
    <td><a href="docs/extras.md#trico-tricks-make-trico-move"><img src="docs/screenshots/extras/trico-tricks-bar.jpg" alt="Trico doing a happy jump next to the boy, with the Trico Tricks bar and its group buttons"></a></td>
    <td><a href="docs/extras.md#tricos-size"><img src="docs/screenshots/extras/big.jpg" alt="A giant Trico"></a></td>
  </tr>
  <tr>
    <td><a href="docs/extras.md#extra-tricos"><img src="docs/screenshots/extras/armored-trico.jpg" alt="An armoured Trico"></a></td>
    <td><a href="docs/extras.md#tricos-size"><img src="docs/screenshots/extras/baby-trico.jpg" alt="A small Trico next to the big one"></a></td>
    <td><a href="docs/extras.md#tricos-coat"><img src="docs/screenshots/extras/fluffy.jpg" alt="A very fluffy Trico on a cliff edge"></a></td>
  </tr>
</table>

> ### [📖 And much more in the extras guide →](docs/extras.md)
> Trico's toilet, the restored Mischief trophy, the trust meter, Trico's helmet and eyes, the
> developers' free camera and Tricopilot, and the story behind every find.

## Sound

The game mixes in 7.1. Set Windows (or your Linux sound server) to 5.1 or 7.1 and every channel
goes to its own speaker; on a stereo device you get a stereo mix-down. In the launcher (Settings,
Audio) or the in-game menu (Controls, Sound) you can pick the **output device** and turn on
**Always send 7.1**: then a stereo headset gets all 8 channels, so Windows Sonic or Dolby Atmos for
Headphones turn them into headphone surround. Both apply at the next start. **Mute game sound**, in the
same place, silences only the game; in the in-game menu it works at once.

## Soundtrack

The launcher's **Soundtrack** page plays all of the game's music from your own game files: 100
pieces, about 110 minutes, sorted by the stage where they play. Takeshi Furukawa's score was
recorded by the London Symphony Orchestra, London Voices and the Trinity Boys Choir. The music is
stored in surround, so you can choose 5.1 or a stereo mix-down. See [docs/soundtrack.md](docs/soundtrack.md).

<p align="center"><img src="docs/screenshots/soundtrack.png" width="80%" alt="The launcher's Soundtrack page"></p>

## Controllers and languages

DualSense, DualShock 4 and Xbox controllers work out of the box, including rumble and the motion
sensor. On the launcher's **Controls** page you can remap buttons, set stick dead zones and
trigger points, check for stick drift, and remap keyboard and mouse. See
[port/packaging/README-player.md](port/packaging/README-player.md).

- **Rumble off:** untick **Rumble during the game** on the Controller page, or **Rumble** under
  Controls in the port's menu. It applies at once.
- **Automatic camera movement off:** the camera only turns when you turn it, with mouse and
  controller, and no longer turns to Trico by itself. The button to look at Trico keeps working.
  Untick **Automatic camera movement** on the Controller page or under Controls in the port's menu.
  It applies at once; cutscenes are not affected.
- **Xbox button icons:** with an Xbox controller the game's button hints and its Controls screen
  (Options > Controls) show an Xbox pad, with the glow on the right button, and the launcher's
  Controller page draws one too. **Button icons**
  (Controller page, or Controls in the port's menu) picks Automatic, PlayStation, Xbox or
  Keyboard and mouse; Automatic follows what you used last (keyboard and mouse when no controller
  is connected).
- **Keyboard and mouse icons:** when you play with keyboard and mouse, the button hints show the
  keys and mouse buttons you set yourself on the launcher's Controls page (WASD for moving, for
  example). With a controller the hints switch back on the next button press. Options > Controls
  then shows the default keys next to the pad; controller players keep the normal picture.
- **Hide button hints:** turns the game's button hint boxes off (issue #84). The tutorial still
  runs in the background, so nothing is skipped, and you can switch it while you play. Off by
  default; on the launcher's Controller page, or under Controls in the port's menu.
- **Quit from anywhere:** with the quit key on the keyboard (Ctrl+X; set your own or turn it off
  under Controls in the port's menu or on the launcher's Controller page: Ctrl or Alt with a letter
  or number, or an F key), or hold the quit combo for 2 seconds
  on a controller (a note shows while you hold; let go to cancel). The window's X and Alt+F4 work
  the same way. It quits the way the game's own Quit does, so settings and progress are saved.
  The game's pause menu (Options) shows your current buttons for quit, the port's menu and
  the QA menu.
- **The developers' own Exit Game option:** we brought it back, in the start menu and the pause
  menu. Its picture and its "are you sure" question were still on the PS4 disc, hidden and
  unfinished, but already in every language of the game. A PS4 game has no need for an Exit
  Game option, so it strongly suggests that the developers once had a PC version in mind.
  Idea by @TruePCgamer, thank you!
- **Your own button combos:** the quit combo, the port's menu and the QA menu
  can each be set to other buttons, on the launcher's **Controller** page (Combos) or
  under Controls in the port's menu. The quit combo is always held for 2 seconds.

<p align="center"><img src="docs/screenshots/extras/xbox-icons.jpg" width="100%" alt="The game's Controls screen and two button hints with an Xbox pad"></p>

<p align="center"><img src="docs/screenshots/extras/kbm-icons.jpg" width="60%" alt="Keyboard and mouse icons from two hints: E or the mouse wheel button, and WASD for moving"></p>

<p align="center"><img src="docs/screenshots/extras/controller.png" width="49%" alt="The launcher's Controls page with a PlayStation controller"> <img src="docs/screenshots/extras/controller-xbox.png" width="49%" alt="The launcher's Controls page with an Xbox controller"></p>

The launcher and in-game menu are in English, with language packs for German, French, Spanish,
Italian, Dutch, Polish, Turkish, Ukrainian, Portuguese (Brazil and Portugal), Japanese, Korean and
Chinese (Simplified and Traditional) (**Settings > Language**). The Portuguese
pack is HayatoG's translation. The others are machine translations, and corrections from native
speakers are welcome; see [port/docs/language-packs.md](port/docs/language-packs.md). The game's
own text and voices are a separate setting.

## For testers

Questions, or want to show your best Trico pictures? Join our [Discord](https://discord.gg/pBWXCptNEU). Please report bugs on
[GitHub](https://github.com/tabnul/the-last-guardian-definitive/issues), so they don't get lost in chat.

- **Jump to any scene:** over 200 start points, from the first cave to the credits. Pick one on
  the launcher's **Start at…** page (your saves are copied first and put back afterwards), or in
  game under Extras > *Jump to a place*.
- **Level select and QA menu:** tick *Level select and QA menu* under Debug in the launcher. For
  level select, hold L1 while the title menu closes. For the QA menu, hold L1 and press L3 in game
  (keyboard: hold 1, press Z). Based on the GoldHEN patch by @illusionyy and @DanielSvoboda; this
  port fixes the black screen and the video memory running out after a few stage switches. Their
  collapsing-bridge freeze fix is always on.
- **Scene check:** a script that visits all 219 start points and records FPS and a screenshot of
  each. See [docs/scene-check.md](docs/scene-check.md).

## Building

```bash
git clone --recursive https://github.com/tabnul/the-last-guardian-definitive.git && cd the-last-guardian-definitive
cd port && TLG_LTO=OFF bash build.sh
```

On Windows, run this in an MSYS2 CLANG64 shell; see
[port/packaging/windows/README.md](port/packaging/windows/README.md). DLSS also needs the DLSS SDK
(`build_dlss.sh`).

## Credits

Thanks to everyone whose work this builds on.

- @thearturord: the [Arico Engine](docs/arico-engine.md), the renderer the port runs on, and its
  settings in the launcher.
- [HayatoG/tlg_pc](https://github.com/HayatoG/tlg_pc): the original port this one was forked from.
- [gow3_pc](https://github.com/FelipePrado0/gow3_pc) and [bloodborne_pc](https://github.com/deadinside28/bloodborne_pc):
  the loader and PS4 system layer it started from. [shadPS4](https://github.com/shadps4-emu/shadPS4):
  the shader translator in the separate shader tool, and some smaller building blocks
  ([port/UPSTREAM.md](port/UPSTREAM.md)).
- @illusionyy and @DanielSvoboda: the GoldHEN level select, QA menu and bridge fix patches.
- [kanjieater](https://github.com/kanjieater): Cross/Circle menu confirmation and the EU 1.03
  Japanese text option.
- Mike Lothian ([@FireBurn](https://github.com/FireBurn)): [UniversalScalers-Vulkan](https://github.com/FireBurn/UniversalScalers-Vulkan),
  which FSR 3.1, FSR 4 and FSR frame generation run on, and the open FSR 4 model files from his
  [Q2RTX](https://github.com/FireBurn/Q2RTX) builds (AMD FidelityFX SDK, MIT).
- Felipe Prado ([@FelipePrado0](https://github.com/FelipePrado0)): shipping the FSR 4 model in the
  packages follows his [SpartanPort](https://github.com/FelipePrado0/SpartanPort).
- Lucas Emiliano ([@devLucasEmiliano](https://github.com/devLucasEmiliano)): the start-up fix for
  DLLs loaded in the PS4 address range ([SpartanPort #1076](https://github.com/FelipePrado0/SpartanPort/pull/1076)).
- [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9) for audio, and
  [vgmstream](https://github.com/vgmstream/vgmstream) for the sound bank layout.
- The in-game menu's letters: [Liberation Sans](https://github.com/liberationfonts/liberation-fonts)
  (SIL Open Font License 1.1) and [DejaVu Sans](https://dejavu-fonts.github.io/) (Bitstream Vera license),
  licences in `port/gpu/third_party/fonts`.
- [4x-UltraSharp](https://huggingface.co/Kim2091/UltraSharp) by Kim2091 (CC BY-NC-SA 4.0), the
  default texture upscale model, and Microsoft's [DirectXTex](https://github.com/microsoft/DirectXTex).
- NVIDIA DLSS, under the NVIDIA DLSS license.
- Intel XeSS (`libxess.dll`, XeSS SDK 3.0), shipped unmodified under the Intel Simplified Software
  License (`XESS-LICENSE.txt`).
- Packed games (.zar): [ZArchive](https://github.com/Exzap/ZArchive) by Exzap (MIT-0), and the
  idea and design from [@R-V-L](https://github.com/R-V-L)'s ZArchive build of
  [gow3_pc](https://github.com/R-V-L/gow3_pc). Thanks to @dwaynevn-git for asking for it (#72).
- The controller drawing: the [RPCS3](https://github.com/RPCS3/rpcs3) DualShock 3 drawing by
  HerrHulaHoop (GPL-2.0), redrawn as a DualShock 4.
- Xbox button icons: the method (swap the game's pad pictures, move the glow) comes from
  [@SulphurS16](https://github.com/SulphurS16)'s [TLG-Port](https://github.com/SulphurS16/TLG-Port).
  The Xbox pad drawing and the code are our own.
- Trophies: the idea, and checking the trophy key right away, also come from
  [@SulphurS16](https://github.com/SulphurS16)'s TLG-Port (#60). Our own code and chime.

## Contributing

Fixes, features, translations and test reports are welcome. See [CONTRIBUTING.md](CONTRIBUTING.md)
for how to report a bug and how to get a change in.

## Maintainers

Maintained by @tabnul and @thearturord.

## License

GPL-2.0, see [port/LICENSE](port/LICENSE).

This is an unofficial fan project. Sony Interactive Entertainment, SIE Japan Studio and genDESIGN
did not make, approve or sponsor it. "The Last Guardian" is a trademark of Sony Interactive
Entertainment. "The Definitive Edition" is our name for the port, not an official release. No
game code, files or art are included.
