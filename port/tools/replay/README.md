# tlg-replay: play one recorded frame without the game

The game writes one frame of its device calls (`arico/device/device_interface.h`), with the data they use, to a file. `tlg-replay` plays that file on the same device layer
and state tracker, without the game, writes the picture as a PNG and compares it with the picture the game made.

## Record a frame

1. Switch off upscaling, frame generation and HDR: in the launcher's settings, or with `TLG_VKB_UPSCALE=0 TLG_VKB_FG=0 TLG_HDR=0`. Anti-aliasing may stay on (see "What is
   compared").
2. Set these environment variables and start the game the usual way:

   | variable | value |
   |---|---|
   | `TLG_TRACE_FRAME` | the frame's number: how many pictures the game has shown before it, counted from its start (4 or more) |
   | `TLG_GPU_LOG` | `info`, to see the recorder's lines in the log |

   For example 3000 is about 100 seconds after the start at 30 frames per second. Be at the wanted place by then and stay there.
   The picture must be visible at that moment: a frame the game has faded to black is recorded in full, but its picture says nothing.
3. The game stands still for a moment and goes on. The log has `trace: recording frame 3000`, `trace: frame 3000 recorded: ...` and, some frames later, `trace: written to
   log/arico_frame_3000.trace`. The file is in the folder the game was started in, and is complete as soon as it has that name.

Leave `TLG_VKB_PAR_ZPASS` and `TLG_VKB_PAR_GBUFFER` unset, or `0`: the recorder needs these two passes made by one thread, and does that by itself when they are unset.

Expect a file of 1 to 3 GB or more, and as much extra memory while it is made. Without `TLG_TRACE_FRAME` the recorder is not between the game and the device at all.

## Play it

In the MSYS2 CLANG64 shell (Windows) or any shell (Linux), in `port`, after a normal `build.sh`:

```
ninja -C out/gpu tlg-replay
out/gpu/tlg-replay --info log/arico_frame_3000.trace
out/gpu/tlg-replay log/arico_frame_3000.trace replayed.png --recorded recorded.png
```

`--info` lists what is in the file and needs no graphics card. Look at its first lines: `programs_left_out`, `objects_unknown`, `textures_with_samples_left_out`,
`textures_without_image`, `memory_not_readable` and `copies_without_room` count what the recorder could not take along. All of them 0 is a complete recording.

The replay prints what it left out as `warning:` lines, and whether the pictures are the same (see "What is compared"). `--tolerance <levels>` allows a difference per colour (0 to 255), `--card
<number>` picks a graphics card. `--verbose` prints a line on stderr for every block of the file before it is played.

If the game's own picture is one single colour, a warning says so: "the same" then proves little, as anything the frame draws may be wrong unseen.

When the replay crashes, the message has the number and name of the call and its block in the file, and the places in the program that led there. When it stops at a failed check of
the draw path (ends with 23 or higher), `--verbose` shows the call as its last line.

| ends with | |
|---|---|
| 0 | done; the pictures are the same |
| 1 | an error or a crash; the message says which, and at which call or block |
| 2 | wrong use |
| 3 | the pictures differ; the message says how much and where |
| 77 | no graphics card it can run on |

Play a file on the kind of card and driver it was recorded on. Another card can have other texture formats and pipeline features; what does not fit is left out with a warning.

## What is compared

Anti-aliasing (DLAA and the like) is not run again in the replay. A frame recorded with it holds the scene twice: as the frame drew it, just before the anti-aliasing, and as it
came out. So the tool compares at two points and prints a line for each:

- `picture before anti-aliasing`: the scene the replay drew against the scene the game drew. This line is the proof that the drawing is the same. It has full precision: when pixels
  differ by less than one of the 255 levels, the line says how many are not the same to the last bit.
- `finished picture (what came out of the anti-aliasing is taken from the file)`: everything after it, such as tone mapping and the menus, made from the recorded result.

Without anti-aliasing there is only the line `finished picture`, and it covers the whole frame.

## What the file holds

A header of 32 bytes (`ARICOTRC`, the version, the frame's number), then blocks, each with its kind, size, number and checksum (`arico/diag/trace_file.h`). A file of another
version, a cut off one or a damaged one is refused with a message that names the block. When the contents of a block change, count `Version` up; old files are not converted.

| block | contents |
|---|---|
| info | the card, the driver, the recorder's counts |
| counters | the memory of all counters at the frame's start |
| object | a buffer, texture, view, sampler, state or vertex layout, as the game described it; before its first use |
| memory | bytes of the game's memory, as the card was going to read them |
| texture | the contents of a texture before its first use in the frame, or after the game loaded new ones |
| program | a pipeline with its translated shaders (SPIR-V), and where they find their data |
| call | a call on the device interface with its arguments and its answer |
| look | how much the anti-aliasing moves the picture and sharpens its textures, for the draws that follow |
| scene | the scene just before the anti-aliasing |
| smoothed | the scene as it came out of the anti-aliasing |
| picture | the finished picture, as the game's card made it |

The file contains the game's textures, meshes and shaders. Do not share it and do not put it in a repository.

Not in the file: the table with which the game turns a vertex layout's formats into the card's own. It is a part of the game's program, so the replay brings one of its own
(`replay_formats.cpp`). A layout with a format that is not in it is refused by its number.

## What is not recorded

- Work the game had handed over but not submitted when the frame began.
- The contents of textures with several samples per pixel (the texture itself is there).
- The work of the anti-aliasing itself (its result is in the file); upscaling, frame generation, HDR output, and everything else that is added on the way to the screen.
- What the processor reads back: labels, fences, occlusion results. The replay makes the work, nobody reads the answers.
- Memory the game changes between the submissions of two queues can arrive too early in the replay.

The finished picture is compared with 8 bits per colour.

## Tests

`trace-file-test` checks the file format and needs no graphics card. `replay-test` (`tests/test_replay.cpp`) records a small frame made in the test with the game's own recorder,
plays it with `tlg-replay` and checks every pixel against the known picture. It needs a graphics card with Vulkan and is skipped where there is none, or with `TLG_TEST_NO_GPU=1`.
