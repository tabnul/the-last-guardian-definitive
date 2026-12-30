# Local changes to gpu/third_party/fsr-vulkan

The submodule points at upstream FireBurn/UniversalScalers-Vulkan (`c64f093`). `build.sh` applies the
patches here to its working tree when they are not applied yet:

- `0001-...`: `FfxFsr4VkCreateInfo.diagnostics` in the FSR 4 v07 provider: the GPU time of each
  pass, as text. The library reads no environment: the game sets the bit from `TLG_FSR4_PROFILE`
  (`arico/output/native_vkb_fsr4.cpp`). `build.sh` replaces the earlier forms of this patch.
- `0002-...`: `#include <mutex>` in the FFX Vulkan backend; libc++ (the Windows MSYS2 CLANG64
  build) does not include it transitively.
- `0003-...`: the rest of the standard includes the FFX 1.1.4 SDK relies on being pulled in
  transitively by libstdc++ but not by libc++ / MinGW: `<cstdlib>` for `_countof`, `<wchar.h>`
  for `swprintf_s`, `<cmath>` for `log2` and `<new>` for placement new.
- `0004-...`: `ffxVkPortableUpscaleContextSetVelocityFactor`, FSR 3's `fVelocityFactor` (how much
  motion cuts the history) in the portable API, for the `fsr_velocity` setting.
- `0005-...`: the FSR 3.1 frame generation context now calls `BridgeBeginFrame` /
  `BridgeRetireFrame` like the upscaler does. Without it every per-frame constant buffer and
  descriptor set stayed untagged (frame id 0) and was never freed, so memory outside VMA grew
  until `ErrorOutOfDeviceMemory` (issue #153).
