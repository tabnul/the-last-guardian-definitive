/* What the window thread gathered for the pad (src/runtime_pad.c): the mouse, and who the keyboard belongs to. Filled in window.cpp. */
#ifndef TLG_WINDOW_MOUSE_H
#define TLG_WINDOW_MOUSE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The mouse, gathered by the window thread while the game has it (SDL relative mode: the window
 * has focus, the port's menu is closed and Esc did not release it; a click takes it again).
 * take: motion in mouse counts and wheel notches since the last call, then cleared. Buttons are
 * bits (1 << (SDL button - 1)): held now, and pressed since the last call (a short click). */
typedef struct {
    float dx, dy;
    uint32_t held, pressed;
    int32_t wheel_up, wheel_down, wheel_left, wheel_right;
    int32_t captured;
} TlgGpuMouse;
void tlggpu_mouse_take(TlgGpuMouse *mouse);
/* 1 while the Steam Deck's own controls are in use in Desktop Mode: the keyboard state then holds
 * Steam's copy of them (deck_echo.h) and must not be read. */
int tlggpu_deck_echo(void);
#ifdef __cplusplus
}
#endif
#endif
