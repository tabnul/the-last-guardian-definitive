# Where the code comes from

This folder started as a copy of **[FelipePrado0/gow3_pc](https://github.com/FelipePrado0/gow3_pc)**
at commit `9a6d17cdb54109b88f9296c0643d6384b62a1aaf` (2026-10-12). That project is a fork of
Supermedo/bloodborne_pc, which in turn derives from [deadinside28/bloodborne_pc](https://github.com/deadinside28/bloodborne_pc).

## What comes from shadPS4

The picture side began with code of [shadPS4](https://github.com/shadps4-emu/shadPS4) (which commit, which later fixes: `gpu/VENDOR.txt`). The emulated graphics
driver, its command processor, its texture and buffer caches and its screen output are gone; the game program links none of shadPS4's shader translator, graphics
driver (`gnmdriver`), screen output (`videoout`) or register types (`amdgpu`). What is still in the tree:

| Folder | What there comes from shadPS4 |
|---|---|
| `tools/shader-build/shader_recompiler/`, `tools/shader-build/common/` | The shader translator and the helpers only it uses, close to the original. It is built into the separate program `tlg-shader-build` (and the developer's tool `tlg-replay`), never into the game. |
| `platform/core/libraries/kernel/equeue*`, the error code headers | The kernel's event queues, close to the original. The game uses them. |
| `platform/vkb_precise_wait.*` | The exact wait before a picture is shown. |
| `arico/vk/` (`vk_context`, `vk_setup`, `vk_swapchain` in `arico/output/`, `vk_convert`, `vk_pipeline`, `vk_sampler`, `vk_resource_pool`, ...) | Setting up Vulkan, pipelines, formats and the swapchain began as shadPS4 code and were rewritten for this engine. |
| `arico/output/video_core/`, `arico/output/shaders/`, `arico/vk/vk_common.h` | `vk_common`, the shaders of the last pass and AMD's FSR 1 as shadPS4 carries it. SMAA and CAS beside them come from their own projects (`gpu/VENDOR.txt`). |
| `arico/formats/`, `arico/device/` (`image_layout`, `image_sizes`, `sampler_words`, `stage_settings`, `surface_format`) | How the console lays out pictures, samplers and shader settings: our own types, first taken over from shadPS4's. |

Other files in `arico/` that carry shadPS4's copyright line are our own code that grew inside files of shadPS4 and moved from there; the line stays with them.
`arico/tracker/` (the command stream) and the hooks on the game's engine have no counterpart in shadPS4. `platform/base/` (types, log, checks, folders, threads)
is our own and took the place of shadPS4's `common/`.

License: **GNU GPL v2 or later** (`LICENSE`). Third-party components keep their own licenses (for example SMAA and AMD CAS, MIT: see `gpu/VENDOR.txt`).

The changes for The Last Guardian (CUSA03627 v1.03) are made here and recorded in the git history.
To bring in upstream fixes, compare against the commit above.

**ISA rewrite** (upstream gow3_pc PR #129, via iss_pc `f79c7a3`, `4e4daad`, `c2c14a0` and the SSE4A from
iss_pc `3727fde`): `src/cpu_check.c`, `src/isa_emulate.c`, `src/isa_rewrite.c`, `scripts/isa_rewrite.py`
and the tests, for CPUs without MOVBE/BMI1/LZCNT/SSE4A (all Intel), brought over from gr2_pc `5c5d84d`; the same
table carries the red zone protection on Windows (iss_pc #45, `scripts/red_zone.py`).
