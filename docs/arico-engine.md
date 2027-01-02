# Arico Engine

<p align="center"><img src="screenshots/arico.jpg" alt="Trico in the armored helmet, horns glowing" width="480"></p>

The Arico Engine draws the game. It is our own translation layer, made only for The Last Guardian,
and it hands the game's drawing straight to your graphics card. Built by
[@thearturord](https://github.com/thearturord), with a great deal of effort, and it shows.

**Why "Arico"?** In the game's own scripts, the armored Trico is called *Arico*. The same creature,
but armored and better suited for a hard job. Just like this engine.

## A native port

The game's own code runs directly on your processor, and its picture goes directly to your graphics
card. The port does not emulate the PS4's graphics chip.

An emulator has to be ready for anything any PS4 game might do. Arico only has to be good at one
game, so it can know that game inside out: what it draws, in which order, and what each piece of
data is for. An emulator has to work that out while the game runs.

## What it brings

**Experience the game as designed, at high frame rates.** The Last Guardian was built for 30 FPS,
and Sony never took it further, not even on PS5. Run it faster and its physics, timers and Trico's
behavior start to go wrong. While building the Arico Engine, @thearturord tracked these spots down
across the whole game and fixed them at the root. At 60 FPS and beyond, the game now plays the way
it was made to, right up to the staff roll at the end.

**Fast, on every PC.** It asks little of your processor. Weaker PCs benefit the most, but a high-end
PC does too wherever the processor is the limit, such as on a high refresh rate screen.

**The Steam Deck at 30 FPS.** The 10 heaviest scenes average 38.5 FPS on a Steam Deck, with the
*Steam Deck FSR 4* preset and its 30 FPS lock taken off to show the real speed. The heaviest
moments can still dip below 30.

| Scenes | Steam Deck, FSR 4 |
|---|---|
| The 10 heaviest scenes, average | 38.5 FPS |
| 10 lighter scenes, average | 40.7 FPS * |
| Trico's fight with the soldiers (`s04 _075_TricoAwakeBattle_001`) | 34 FPS |
| Waterside garden (`s04 _110_WatersideGarden_001`) | 37 FPS |
| The roof (`s15 _020_SF_CH_Roof`) | 42 FPS |
| The Nest: into the ruins (`s12_TheNest _050_Run_into_Ruins`) | 46 FPS * |

\* Measured before the performance improvements of January 2027, and not measured again since.

**Everything on board.** Upscaling, anti-aliasing, frame generation, HDR, sharpening, texture packs:
it all works here.

## Where the game goes from here

The Arico Engine draws every frame itself, so every step of the picture is open to us:

- **Ray-traced shadows** from the lanterns and torches in the dark halls.
- **Real light shafts**, with sunlight falling through leaves, windows and broken roofs.
- **Softer, more natural shading** in the corners and crevices of the ruins.
- **Reflections** in the water pools.
- **Full detail further out**, so the far landscape stays sharp.

None of this is in the game yet, but all of it is within reach.

## How it works

The Arico Engine catches the drawing at the source and hands it to the graphics card directly:

1. **The game asks for something to be drawn:** Trico, a wall, a blade of grass. Arico listens in at
   more than 500 places in the game, so it hears the request the moment it is made.
2. **Arico translates it** into Vulkan, the language of modern graphics cards on Windows and Linux.
   It knows what the game means, so it does not have to guess.
3. **Your graphics card draws it.** Then Arico finishes the picture: upscaling, HDR, frame
   generation, and on to your screen.

**And the shaders?** Shaders are the small programs that give every surface its look. The game brings
them in PS4 form, so they have to be translated for your graphics card. That happens once: the result
is saved on your PC and used again the next time you play.

## Good to know

- **Nothing to choose.** The game always runs on the Arico Engine.
- **Steam Deck:** pick the *Steam Deck FSR 4* entry in the launcher's preset list.
- **A game version Arico does not know:** the game does not start, and a message says why.
- **Something looks wrong or runs badly?** Please report it with the log, so it can be fixed.
