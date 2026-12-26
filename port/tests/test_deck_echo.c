/* The Steam Deck's controls against Steam's desktop layout (src/deck_echo.h). */
#include <assert.h>
#include <stdio.h>
#include "../src/deck_echo.h"

int main(void) {
    /* The Deck and both Steam Controllers; not Steam's virtual gamepad, not another maker's. */
    assert(deck_echo_device(0x28de,0x1205) && deck_echo_device(0x28de,0x1102) && deck_echo_device(0x28de,0x1142));
    assert(deck_echo_device(0x28de,0x1302) && deck_echo_device(0x28de,0x1303) && deck_echo_device(0x28de,0x1304) && deck_echo_device(0x28de,0x1305));
    assert(!deck_echo_device(0x28de,0x11ff) && !deck_echo_device(0x045e,0x1205));
    DeckEcho s={0};
    /* Nothing of the Deck used yet: every key works. */
    assert(!deck_echo_key(&s,0,SDL_SCANCODE_UP,false) && !deck_echo_key(&s,0,SDL_SCANCODE_W,false));
    /* A at rest changes nothing; A pressed turns the filter on, once. */
    assert(!deck_echo_pad(&s,1000,0,false) && !s.on);
    assert(deck_echo_pad(&s,1000,0,true) && s.on);
    assert(!deck_echo_pad(&s,1010,48,true));
    /* The layout's keys are dropped, also long after the last touch (key before gamepad event). */
    assert(deck_echo_key(&s,1010,SDL_SCANCODE_RETURN,false));
    deck_echo_pad(&s,1100,0,false);
    /* The stick is still held: letters of a custom layout are dropped too, hotkeys are not. */
    assert(deck_echo_key(&s,9000,SDL_SCANCODE_W,false) && !deck_echo_key(&s,9000,SDL_SCANCODE_F10,false) && s.on);
    deck_echo_pad(&s,9000,48,false);
    assert(!s.held);
    assert(deck_echo_key(&s,9100,SDL_SCANCODE_W,false)); /* just released */
    assert(deck_echo_key(&s,60000,SDL_SCANCODE_UP,false) && deck_echo_key(&s,60000,SDL_SCANCODE_ESCAPE,false));
    assert(deck_echo_key(&s,60000,SDL_SCANCODE_W,true)); /* a repeat is no new press */
    /* A real keyboard: a letter with the controls at rest, then every key works. */
    assert(!deck_echo_key(&s,60000,SDL_SCANCODE_W,false) && !s.on);
    assert(!deck_echo_key(&s,60001,SDL_SCANCODE_UP,false) && !deck_echo_key(&s,60001,SDL_SCANCODE_ESCAPE,false));
    /* And back to the Deck's controls. */
    assert(deck_echo_pad(&s,70000,49,true) && deck_echo_key(&s,70000,SDL_SCANCODE_LEFT,false));
    puts("PASS: Deck controls against Steam's desktop layout");
}
