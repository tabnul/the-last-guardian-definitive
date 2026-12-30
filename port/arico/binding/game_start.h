/* What the loader (src/probe.c, which is C) calls of the renderer once the game program is in memory. */
#ifndef TLG_GAME_START_H
#define TLG_GAME_START_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* VKB: puts the renderer's hooks (the hooks file of the game) into the game program, once the eboot is loaded and patched
 * and before it runs. 1 = done, 0 = this is not a game the engine knows: no hook is in, and the game must not start. */
int tlggpu_install_hooks(uintptr_t image_base, uint64_t image_size);
#ifdef __cplusplus
}
#endif
#endif
