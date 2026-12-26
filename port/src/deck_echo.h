/* The Steam Deck's own controls in Desktop Mode, and a Steam Controller on any PC where Steam runs
 * ("Deck" below means either). Steam's desktop layout turns them into a keyboard
 * and mouse (left stick: arrow keys, right stick and trackpad: mouse, A: Enter, B: Esc, triggers:
 * clicks) while SDL reads the same controls as a gamepad, so every move arrives twice. Once the
 * Deck's controls are used, the keyboard and mouse are ignored until a key that Steam's layout does
 * not send is pressed with the controls at rest: that is a real keyboard. No timing is needed for the
 * layout's own keys, so it does not matter whether the key or the gamepad event comes first.
 * In Gaming Mode SDL sees Steam's virtual gamepad instead (28de:11ff) and none of this runs.
 * Used by the window thread (gpu/shim/window.cpp); tested in tests/test_deck_echo.c. */
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

enum { DECK_VENDOR=0x28de, DECK_AXIS_ACTIVE=8000, DECK_REST_MS=250 };

/* Controllers Steam's desktop layout plays as keys and mouse. Steam's virtual gamepad (11ff) is not
 * one: Steam sends no desktop keys next to it. */
static inline bool deck_echo_device(uint16_t vendor, uint16_t product) {
    if (vendor!=DECK_VENDOR) return false;
    switch (product) {
    case 0x1205: /* Steam Deck */
    case 0x1102: case 0x1105: case 0x1106: case 0x1142: /* Steam Controller (2015): cable, Bluetooth, dongle */
    case 0x1302: case 0x1303: case 0x1304: case 0x1305: /* Steam Controller (new): cable, Bluetooth, dongles */
        return true;
    default:
        return false;
    }
}

typedef struct {
    bool on;          /* the Deck's controls are in use: keyboard and mouse are echoes */
    uint64_t held;    /* controls off their rest position: buttons, then axes from bit 48 */
    uint64_t last_ms; /* last time one of them was */
} DeckEcho;

/* A button or axis of the Deck's gamepad changed. True when this turned the filter on. */
static inline bool deck_echo_pad(DeckEcho *s, uint64_t now_ms, unsigned bit, bool active) {
    const uint64_t mask=1ull<<(bit & 63);
    if (active || (s->held & mask)) s->last_ms=now_ms;
    s->held=active ? s->held|mask : s->held&~mask;
    if (!active || s->on) return false;
    s->on=true;
    return true;
}

/* Keys Steam's desktop layout sends for the Deck's controls. */
static inline bool deck_echo_layout_key(SDL_Scancode k) {
    switch (k) {
    case SDL_SCANCODE_UP: case SDL_SCANCODE_DOWN: case SDL_SCANCODE_LEFT: case SDL_SCANCODE_RIGHT:
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_SPACE: case SDL_SCANCODE_TAB:
    case SDL_SCANCODE_PAGEUP: case SDL_SCANCODE_PAGEDOWN:
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_LALT: case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_LGUI:
        return true;
    default:
        return false;
    }
}

/* The port's own hotkeys work at any time. */
static inline bool deck_echo_hotkey(SDL_Scancode k) {
    return (k>=SDL_SCANCODE_F1 && k<=SDL_SCANCODE_F12) || k==SDL_SCANCODE_INSERT || k==SDL_SCANCODE_PRINTSCREEN;
}

/* A key went down. True: drop it. May turn the filter off (a real keyboard). */
static inline bool deck_echo_key(DeckEcho *s, uint64_t now_ms, SDL_Scancode k, bool repeat) {
    if (!s->on || deck_echo_hotkey(k)) return false;
    /* A layout of the player's own can send letters too: not while a control is held. */
    if (repeat || deck_echo_layout_key(k) || s->held || now_ms-s->last_ms<DECK_REST_MS) return true;
    s->on=false;
    return false;
}
