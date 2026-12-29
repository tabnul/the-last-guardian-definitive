# Arico Engine

<p align="center"><img src="screenshots/arico.jpg" alt="Trico in the armored helmet, horns glowing" width="480"></p>

The Arico Engine draws the game. The engine before it, the Classic Engine, pretended to be the
PS4's graphics chip. Arico does not pretend: it hands the game's drawing straight to your graphics
card. Built by
[@thearturord](https://github.com/thearturord), with a great deal of effort, and it shows.

**Why "Arico"?** In the game's own scripts, the armored Trico is called *Arico*. The same creature,
but armored and better suited for a hard job. Just like this engine.

## What it brings

**Experience the game as designed, at high frame rates.** The Last Guardian was built for 30 FPS,
and Sony never took it further, not even on PS5. Run it faster and its physics, timers and Trico's
behavior start to go wrong. While building the Arico Engine, @thearturord tracked these spots down
across the whole game and fixed them at the root. At 60 FPS and beyond, the game now plays the way
it was made to, including the staff roll at the end,
which the Classic Engine held at 30 FPS.

**More FPS, on every PC.** It frees up processor time. Weaker PCs gain the most, but a high-end
PC gains too wherever the processor is the limit, such as on a high refresh rate screen.

**The Steam Deck at 30 FPS. Finally.** On the Classic Engine, none of the 10 heaviest scenes
reached 30 FPS on a Steam Deck. On the Arico Engine, all of them do (same settings, lock off,
measured with FSR 3.1 while both engines were still in the port):

| Scenes | Classic Engine | Arico Engine | Gain |
|---|---|---|---|
| **The 10 heaviest scenes** (average) | 21 FPS | **33.5 FPS** | **+60%** |
| **10 lighter scenes** (average) | 30.5 FPS | **42 FPS** | **+39%** |
| Trico's fight with the soldiers (`s04 _075_TricoAwakeBattle_001`) | 20 FPS | **30 FPS** | +52% |
| Waterside garden (`s04 _110_WatersideGarden_001`) | 21 FPS | **31 FPS** | +49% |
| The roof (`s15 _020_SF_CH_Roof`) | 20 FPS | **37 FPS** | +88% |
| The Nest: into the ruins (`s12_TheNest _050_Run_into_Ruins`) | 38 FPS | **52 FPS** | +38% |

The *Steam Deck FSR 4* preset uses FSR 4 for a cleaner picture, at about 3 FPS less.

**Nothing left out.** Upscaling, anti-aliasing, frame generation, HDR, sharpening, texture packs:
everything the Classic Engine offered works here too.

## Where the game goes from here

The Arico Engine draws every frame itself, so every step of the picture is open to us:

- **Ray-traced shadows** from the lanterns and torches in the dark halls.
- **Real light shafts**, with sunlight falling through leaves, windows and broken roofs.
- **Softer, more natural shading** in the corners and crevices of the ruins.
- **Reflections** in the water pools.
- **Full detail further out**, so the far landscape stays sharp.

None of this is in the game yet, but none of it was within reach before. The engine also keeps
moving away from the shadPS4 code it started from, towards an engine that stands fully on its own.

## How it works

The Classic Engine turned the game's drawing into PS4 command lists, then read them back,
translated them and copied the game's memory to the graphics card, all on the processor, every
frame. The Arico Engine catches the drawing at the source and hands it to the graphics card
directly. No command lists, no copies. Only the PS4 shaders are still translated, once.

## Good to know

- **Nothing to choose.** The game always runs on the Arico Engine. If you had the Classic Engine
  selected, the launcher tells you once that it is gone; your other settings stay as they were.
- **Steam Deck:** pick the *Steam Deck FSR 4* entry in the launcher's preset list.
- **A game version Arico does not know:** the game does not start, and a message says why.
- **Something looks wrong or runs badly?** Please report it with the log, so it can be fixed. The last
  release with the Classic Engine is
  [v0.99.3](https://github.com/tabnul/the-last-guardian-definitive/releases/tag/v0.99.3-release).
