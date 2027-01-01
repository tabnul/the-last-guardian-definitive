#pragma once
#include <stdint.h>
#include <string.h>

/* Camera auto-center off (issue #220; tlg.ini camera_auto_center=0). The game turns the camera by
 * itself in nine ways; each has a hook that stops it while the setting is off. They leave the game's
 * own way alone when the camera in use takes no camera input (turn speed 0: cutscenes, fixed cameras).
 *
 * 1. Wait (0x6a59d4). The player's camera input (stick, or the mouse through install_mouse_camera)
 *    starts a short wait in cam+0x2748. While it runs, the game marks the camera as steered by the
 *    player and leaves it alone; then the mark goes and the camera may turn to the direction set for
 *    the place. With the setting off the wait is not counted down, and one that has run out starts
 *    again: the camera is held from the moment the setting goes off, without input from the player. It
 *    runs out as always when the camera keeps the player's turn within a range (less than 180 degrees
 *    to a side: staged views).
 *    Replaced: vucomiss xmm1, xmm0; jae 0x6a59f7 (run out); vsubss xmm0, xmm0, xmm2; vmovss [rbx], xmm0
 *    (rbx = cam+0x2748, xmm0 = the wait). rax and the flags are free at this place; xmm1 is not (0,
 *    the game reads it afterwards).
 *
 * 2. Focus (0x6e70d9). Each frame the game picks something to look at, mostly Trico, and turns the
 *    camera to it. Its flags say "no up/down turn" (4) and "no sideways turn" (8); with the setting
 *    off the game sees both as set. The focus itself stays (distance to the boy). Not for the focus the player asks for, the look-at-Trico button and the
 *    gestures: the game's entries game.GazeTrico* and game.Gesture*.
 *    Replaced: mov rax, [r13+0x21c0]; mov ecx, [rax+0x24]. The flags are free at this place.
 *
 * 3. Level (0x706f4d). While the boy walks, the game brings a view that looks up (above -15 degrees)
 *    down again, also during the wait of 1. With the setting off the game goes on at 0x706f6f, as it
 *    does for a view that is not too high.
 *    Replaced: mov eax, [rax+0x5c]; vxorps xmm4, xmm4, xmm4. The flags are free at this place.
 *
 * 4. Reset (0x6a763c). The game ends the wait of 1 at once when it takes up a new staged focus (Trico
 *    coming into view in the cave) or when the boy walks into a place marked "center on entry". With
 *    the setting off it does so only when it also cuts to a new view: the test for that is the game's
 *    own, a few instructions further on. Otherwise it goes on at 0x6a76cb, behind the reset.
 *    Replaced: and eax, 0x100; jne 0x6a764f (the reset). rax, rcx and the flags are free at 0x6a76cb.
 *
 * 5. Follow (0x709414). When the boy moves a little within the picture, the camera stands still and
 *    turns after him, also during the wait of 1. With the setting off the game does not see its mark
 *    for this and the camera moves along with the boy, as it does for larger steps.
 *    Replaced: test byte [r15+0x2441], 4. The game goes on with a jne on the result.
 *
 * 6. Obstacle (0x70b4a2). When something is about to come between the camera and the boy, the game marks
 *    it and swings the camera around it, also during the wait of 1. With the setting off it is not
 *    marked while the camera is steered by the player (cam+0x2200, 1). The camera still moves closer,
 *    as it does while the player turns it.
 *    Replaced: or byte [r13+0x2442], 2. rax and the flags are free at this place.
 *
 * 7. Near (0x6db9c8). Something right next to the camera or the boy pushes the view away from it. With
 *    the setting off this check is skipped while the camera is steered by the player, as the game does
 *    for a camera without it.
 *    Replaced: mov eax, [r12]; test al, 1. The game goes on with a je on the result; rax is free there.
 *
 * 8. Squeezed (0x6dc57b). A camera pushed close to the boy for a while turns away to get more room.
 *    Skipped as 7: the game goes on at 0x6dc5a6, as for a camera without it.
 *    Replaced: mov rax, [rbx+0x2128]. rcx and the flags are free there, and rax at 0x6dc5a6.
 *
 * 9. Aim (0x6e7783). Apart from turning the camera (2), the game aims the view itself at the focus: its
 *    mark for that (cam+0x2431, 8) makes the focus the point the camera looks at. With the setting off
 *    the mark is cleared and the camera looks at its usual point near the boy. Not for the focus the
 *    player asks for, as 2. The game's question "does the camera look at the focus" (0x62e990) reads the
 *    same mark, so it gets "no" then.
 *    Replaced: or byte [r13+0x2431], 8. rax = the focus, the game reads it next; the flags are free. */
enum { CAMERA_HOLD_BYTES = 14, CAMERA_FOCUS_BYTES = 10, CAMERA_LEVEL_BYTES = 7, CAMERA_RESET_BYTES = 7,
       CAMERA_FOLLOW_BYTES = 8, CAMERA_OBSTACLE_BYTES = 8, CAMERA_NEAR_BYTES = 6, CAMERA_SQUEEZE_BYTES = 7,
       CAMERA_AIM_BYTES = 8, CAMERA_HOLD_SITES = 9, CAMERA_HOLD_STUB_MAX = 128 };
static const unsigned char camera_hold_code[CAMERA_HOLD_BYTES] = 
    {0xc5,0xf8,0x2e,0xc8,0x73,0x1d,0xc5,0xfa,0x5c,0xc2,0xc5,0xfa,0x11,0x03};
static const unsigned char camera_focus_code[CAMERA_FOCUS_BYTES] = {0x49,0x8b,0x85,0xc0,0x21,0,0,0x8b,0x48,0x24};
static const unsigned char camera_level_code[CAMERA_LEVEL_BYTES] = {0x8b,0x40,0x5c,0xc5,0xd8,0x57,0xe4};
static const unsigned char camera_reset_code[CAMERA_RESET_BYTES] = {0x25,0,1,0,0,0x75,0x0c};
static const unsigned char camera_follow_code[CAMERA_FOLLOW_BYTES] = {0x41,0xf6,0x87,0x41,0x24,0,0,4};
static const unsigned char camera_obstacle_code[CAMERA_OBSTACLE_BYTES] = {0x41,0x80,0x8d,0x42,0x24,0,0,2};
static const unsigned char camera_near_code[CAMERA_NEAR_BYTES] = {0x41,0x8b,0x04,0x24,0xa8,1};
static const unsigned char camera_squeeze_code[CAMERA_SQUEEZE_BYTES] = {0x48,0x8b,0x83,0x28,0x21,0,0};
static const unsigned char camera_aim_code[CAMERA_AIM_BYTES] = {0x41,0x80,0x8d,0x31,0x24,0,0,8};

static inline unsigned char *camera_hold_put(unsigned char *s, const void *code, size_t size) {
    memcpy(s, code, size); return s + size;
}
static inline unsigned char *camera_hold_back(unsigned char *s, uintptr_t back) {   /* jmp back */
    static const unsigned char jump[] = {0xff,0x25,0,0,0,0};
    return camera_hold_put(camera_hold_put(s, jump, sizeof jump), &back, 8);
}

/* Each writes a stub at s and return its end. auto_center: one byte, 0 = hold. back: where the game goes on. */
/* expired: where it goes on once the wait has run out. */
static inline unsigned char *camera_hold_stub(unsigned char *s, const volatile void *auto_center,
                                              uintptr_t expired, uintptr_t back) {
    static const unsigned char test[] = {
        0x80,0x38,0x00,                                     /*  0 cmp byte [rax],0                    */
        0x75,44,                                            /*  3 jne count                           */
        0x49,0x8b,0x87,0xf8,0x20,0x00,0x00,                 /*  5 mov rax,[r15+0x20f8]   input block  */
        0x8b,0x40,0x04,                                     /* 12 mov eax,[rax+4]        turn speed   */
        0x01,0xc0,                                          /* 15 add eax,eax            0 or -0      */
        0x74,30,                                            /* 17 je count                            */
        0x49,0x8b,0x87,0xe0,0x20,0x00,0x00,                 /* 19 mov rax,[r15+0x20e0]   orbit block  */
        0x81,0x78,0x44,0x00,0x00,0x34,0x43,                 /* 26 cmp dword [rax+0x44],180.0f         */
        0x7c,14,                                            /* 33 jl count                            */
        0xc5,0xf8,0x2e,0xc8,                                /* 35 vucomiss xmm1,xmm0                  */
        0x72,22,                                            /* 39 jb done                still running */
        0xc7,0x03,0x00,0x00,0x00,0x3f,                      /* 41 mov dword [rbx],0.5f   start again  */
        0xeb,14,                                            /* 47 jmp done                            */
        0xc5,0xf8,0x2e,0xc8,                                /* 49 count: the game's own               */
        0x73,22,                                            /* 53 jae expired (77)                    */
        0xc5,0xfa,0x5c,0xc2,0xc5,0xfa,0x11,0x03};           /* 55; done: 63                           */
    const uintptr_t flag = (uintptr_t)auto_center;
    *s++ = 0x48; *s++ = 0xb8; s = camera_hold_put(s, &flag, 8);          /* mov rax, auto_center */
    s = camera_hold_put(s, test, sizeof test);
    s = camera_hold_back(s, back);                                       /* done (14 bytes) */
    return camera_hold_back(s, expired);
}

/* names: the game's name table, 32 bytes an entry, each starting with a pointer to the text. */
static inline unsigned char *camera_focus_stub(unsigned char *s, const volatile void *auto_center,
                                               uintptr_t names, uintptr_t back) {
    static const unsigned char input[] = {
        0x80,0x3a,0x00,                             /*  0 cmp byte [rdx],0 */
        0x75,75,                                    /*  3 jne done */
        0x49,0x8b,0x95,0xf8,0x20,0x00,0x00,         /*  5 mov rdx,[r13+0x20f8]   input block */
        0x8b,0x52,0x04,                             /* 12 mov edx,[rdx+4]        turn speed */
        0x01,0xd2,                                  /* 15 add edx,edx            0 or -0 */
        0x74,61};                                   /* 17 je done */
    static const unsigned char name[] = {
        0x8b,0x90,0x3c,0x01,0x00,0x00,              /* 29 mov edx,[rax+0x13c]    name number */
        0x48,0xc1,0xe2,0x05,                        /* 35 shl rdx,5 */
        0x48,0x8b,0x14,0x11,                        /* 39 mov rdx,[rcx+rdx]      name */
        0x8b,0x48,0x24,                             /* 43 mov ecx,[rax+0x24] */
        0x48,0x85,0xd2,                             /* 46 test rdx,rdx */
        0x74,26,                                    /* 49 je hold */
        0x81,0x3a,'g','a','m','e',                  /* 51 cmp dword [rdx],"game" */
        0x75,18,                                    /* 57 jne hold */
        0x81,0x7a,0x05,'G','e','s','t',             /* 59 cmp dword [rdx+5],"Gest" */
        0x74,12,                                    /* 66 je done */
        0x81,0x7a,0x08,'e','T','r','i',             /* 68 cmp dword [rdx+8],"eTri"  (GazeTrico) */
        0x74,3,                                     /* 75 je done */
        0x83,0xc9,0x0c};                            /* 77 hold: or ecx,4|8 */
    const uintptr_t flag = (uintptr_t)auto_center;
    s = camera_hold_put(s, camera_focus_code, sizeof camera_focus_code);
    *s++ = 0x52;                                                         /* push rdx */
    *s++ = 0x48; *s++ = 0xba; s = camera_hold_put(s, &flag, 8);          /* mov rdx, auto_center */
    s = camera_hold_put(s, input, sizeof input);
    *s++ = 0x48; *s++ = 0xb9; s = camera_hold_put(s, &names, 8);         /* 19 mov rcx, names */
    s = camera_hold_put(s, name, sizeof name);
    *s++ = 0x5a;                                                         /* done: pop rdx */
    return camera_hold_back(s, back);
}

/* level: where the game goes on for a view that is not too high. */
static inline unsigned char *camera_level_stub(unsigned char *s, const volatile void *auto_center,
                                               uintptr_t level, uintptr_t back) {
    static const unsigned char test[] = {
        0x80,0x39,0x00,                             /*  0 cmp byte [rcx],0 */
        0x75,30,                                    /*  3 jne own */
        0x49,0x8b,0x8c,0x24,0xf8,0x20,0x00,0x00,    /*  5 mov rcx,[r12+0x20f8]   input block */
        0x8b,0x49,0x04,                             /* 13 mov ecx,[rcx+4]        turn speed */
        0x01,0xc9,                                  /* 16 add ecx,ecx            0 or -0 */
        0x74,15,                                    /* 18 je own */
        0x59};                                      /* 20 pop rcx, and on to level (14 bytes) */
    const uintptr_t flag = (uintptr_t)auto_center;
    *s++ = 0x51;                                                         /* push rcx */
    *s++ = 0x48; *s++ = 0xb9; s = camera_hold_put(s, &flag, 8);          /* mov rcx, auto_center */
    s = camera_hold_put(s, test, sizeof test);
    s = camera_hold_back(s, level);
    *s++ = 0x59;                                                         /* 35 own: pop rcx */
    s = camera_hold_put(s, camera_level_code, sizeof camera_level_code);
    return camera_hold_back(s, back);
}

/* reset: the game's reset. skip: where it goes on without one. */
static inline unsigned char *camera_reset_stub(unsigned char *s, const volatile void *auto_center,
                                               uintptr_t reset, uintptr_t skip, uintptr_t back) {
    static const unsigned char test[] = {
        0x80,0x39,0x00,                             /*  0 cmp byte [rcx],0 */
        0x75,66,                                    /*  3 jne own */
        0x49,0x8b,0x8e,0xf8,0x20,0x00,0x00,         /*  5 mov rcx,[r14+0x20f8]   input block */
        0x8b,0x49,0x04,                             /* 12 mov ecx,[rcx+4]        turn speed */
        0x01,0xc9,                                  /* 15 add ecx,ecx            0 or -0 */
        0x74,52,                                    /* 17 je own */
        0x85,0xc0,                                  /* 19 test eax,eax           a new staged focus? */
        0x74,34,                                    /* 21 je skip */
        0x49,0x8b,0x8e,0x70,0x21,0x00,0x00,         /* 23 mov rcx,[r14+0x2170]   the focus */
        0x48,0x85,0xc9,                             /* 30 test rcx,rcx */
        0x74,22,                                    /* 33 je skip */
        0xf6,0x81,0x88,0x05,0x00,0x00,0x08,         /* 35 test byte [rcx+0x588],8    cuts to its view */
        0x74,13,                                    /* 42 je skip */
        0x49,0x8b,0x4e,0x28,                        /* 44 mov rcx,[r14+0x28] */
        0x83,0xb9,0x8c,0x01,0x00,0x00,0x04,         /* 48 cmp dword [rcx+0x18c],4 */
        0x75,14};                                   /* 55 jne own; skip (14 bytes), 57 */
    static const unsigned char own[] = {0x85,0xc0,0x74,14};              /* test eax,eax; je back */
    const uintptr_t flag = (uintptr_t)auto_center;
    s = camera_hold_put(s, camera_reset_code, 5);                        /* and eax, 0x100 */
    *s++ = 0x48; *s++ = 0xb9; s = camera_hold_put(s, &flag, 8);          /* mov rcx, auto_center */
    s = camera_hold_put(s, test, sizeof test);
    s = camera_hold_back(s, skip);
    s = camera_hold_put(s, own, sizeof own);
    s = camera_hold_back(s, reset);
    return camera_hold_back(s, back);
}

static inline unsigned char *camera_follow_stub(unsigned char *s, const volatile void *auto_center, uintptr_t back) {
    static const unsigned char test[] = {
        0x80,0x38,0x00,                             /*  0 cmp byte [rax],0 */
        0x75,18,                                    /*  3 jne own */
        0x49,0x8b,0x87,0xf8,0x20,0x00,0x00,         /*  5 mov rax,[r15+0x20f8]   input block */
        0x8b,0x40,0x04,                             /* 12 mov eax,[rax+4]        turn speed */
        0x01,0xc0,                                  /* 15 add eax,eax            0 or -0 */
        0x74,4,                                     /* 17 je own */
        0x39,0xc0,                                  /* 19 cmp eax,eax            as if not marked */
        0xeb,CAMERA_FOLLOW_BYTES};                  /* 21 jmp done; own: the game's own test, 23 */
    const uintptr_t flag = (uintptr_t)auto_center;
    *s++ = 0x50;                                                         /* push rax */
    *s++ = 0x48; *s++ = 0xb8; s = camera_hold_put(s, &flag, 8);          /* mov rax, auto_center */
    s = camera_hold_put(s, test, sizeof test);
    s = camera_hold_put(s, camera_follow_code, sizeof camera_follow_code);
    *s++ = 0x58;                                                         /* done: pop rax, flags stay */
    return camera_hold_back(s, back);
}

static inline unsigned char *camera_obstacle_stub(unsigned char *s, const volatile void *auto_center, uintptr_t back) {
    static const unsigned char test[] = {
        0x80,0x38,0x00,                             /*  0 cmp byte [rax],0 */
        0x75,24,                                    /*  3 jne own */
        0x49,0x8b,0x85,0xf8,0x20,0x00,0x00,         /*  5 mov rax,[r13+0x20f8]   input block */
        0x8b,0x40,0x04,                             /* 12 mov eax,[rax+4]        turn speed */
        0x01,0xc0,                                  /* 15 add eax,eax            0 or -0 */
        0x74,10,                                    /* 17 je own */
        0x41,0xf6,0x85,0x00,0x22,0x00,0x00,0x01,    /* 19 test byte [r13+0x2200],1   steered by the player */
        0x75,CAMERA_OBSTACLE_BYTES};                /* 27 jne done; own: the game's own, 29 */
    const uintptr_t flag = (uintptr_t)auto_center;
    *s++ = 0x48; *s++ = 0xb8; s = camera_hold_put(s, &flag, 8);          /* mov rax, auto_center */
    s = camera_hold_put(s, test, sizeof test);
    s = camera_hold_put(s, camera_obstacle_code, sizeof camera_obstacle_code);
    return camera_hold_back(s, back);                                    /* done */
}

/* For 7 and 8: on to own (held bytes further) unless the camera is held; rbx = the camera, rax is used. */
static inline unsigned char *camera_held_test(unsigned char *s, const volatile void *auto_center, unsigned char held) {
    const unsigned char test[] = {
        0x80,0x38,0x00,                             /*  0 cmp byte [rax],0 */
        0x75,(unsigned char)(23 + held),            /*  3 jne own */
        0x48,0x8b,0x83,0xf8,0x20,0x00,0x00,         /*  5 mov rax,[rbx+0x20f8]   input block */
        0x8b,0x40,0x04,                             /* 12 mov eax,[rax+4]        turn speed */
        0x01,0xc0,                                  /* 15 add eax,eax            0 or -0 */
        0x74,(unsigned char)(9 + held),             /* 17 je own */
        0xf6,0x83,0x00,0x22,0x00,0x00,0x01,         /* 19 test byte [rbx+0x2200],1   steered by the player */
        0x74,held};                                 /* 26 je own; 28 */
    const uintptr_t flag = (uintptr_t)auto_center;
    *s++ = 0x48; *s++ = 0xb8; s = camera_hold_put(s, &flag, 8);          /* mov rax, auto_center */
    return camera_hold_put(s, test, sizeof test);
}

static inline unsigned char *camera_near_stub(unsigned char *s, const volatile void *auto_center, uintptr_t back) {
    static const unsigned char held[] = {0x31,0xc0,0xeb,CAMERA_NEAR_BYTES};   /* xor eax,eax; jmp done */
    s = camera_held_test(s, auto_center, sizeof held);
    s = camera_hold_put(s, held, sizeof held);
    s = camera_hold_put(s, camera_near_code, sizeof camera_near_code);
    return camera_hold_back(s, back);                                    /* done, flags stay */
}

/* skip: where the game goes on without the check. */
static inline unsigned char *camera_squeeze_stub(unsigned char *s, const volatile void *auto_center,
                                                 uintptr_t skip, uintptr_t back) {
    s = camera_held_test(s, auto_center, 14);
    s = camera_hold_back(s, skip);                                       /* 14 bytes */
    s = camera_hold_put(s, camera_squeeze_code, sizeof camera_squeeze_code);
    return camera_hold_back(s, back);
}

/* names: as for camera_focus_stub. */
static inline unsigned char *camera_aim_stub(unsigned char *s, const volatile void *auto_center,
                                             uintptr_t names, uintptr_t back) {
    static const unsigned char input[] = {
        0x80,0x3a,0x00,                             /*  0 cmp byte [rdx],0 */
        0x75,79,                                    /*  3 jne own */
        0x49,0x8b,0x95,0xf8,0x20,0x00,0x00,         /*  5 mov rdx,[r13+0x20f8]   input block */
        0x8b,0x52,0x04,                             /* 12 mov edx,[rdx+4]        turn speed */
        0x01,0xd2,                                  /* 15 add edx,edx            0 or -0 */
        0x74,65};                                   /* 17 je own */
    static const unsigned char name[] = {
        0x8b,0x90,0x3c,0x01,0x00,0x00,              /* 29 mov edx,[rax+0x13c]    name number */
        0x48,0xc1,0xe2,0x05,                        /* 35 shl rdx,5 */
        0x48,0x8b,0x14,0x11,                        /* 39 mov rdx,[rcx+rdx]      name */
        0x48,0x85,0xd2,                             /* 43 test rdx,rdx */
        0x74,26,                                    /* 46 je clear */
        0x81,0x3a,'g','a','m','e',                  /* 48 cmp dword [rdx],"game" */
        0x75,18,                                    /* 54 jne clear */
        0x81,0x7a,0x05,'G','e','s','t',             /* 56 cmp dword [rdx+5],"Gest" */
        0x74,19,                                    /* 63 je own */
        0x81,0x7a,0x08,'e','T','r','i',             /* 65 cmp dword [rdx+8],"eTri"  (GazeTrico) */
        0x74,10,                                    /* 72 je own */
        0x41,0x80,0xa5,0x31,0x24,0x00,0x00,0xf7,    /* 74 clear: and byte [r13+0x2431],~8 */
        0xeb,CAMERA_AIM_BYTES};                     /* 82 jmp done; own: the game's own, 84 */
    const uintptr_t flag = (uintptr_t)auto_center;
    *s++ = 0x52; *s++ = 0x51;                                            /* push rdx; push rcx */
    *s++ = 0x48; *s++ = 0xba; s = camera_hold_put(s, &flag, 8);          /* mov rdx, auto_center */
    s = camera_hold_put(s, input, sizeof input);
    *s++ = 0x48; *s++ = 0xb9; s = camera_hold_put(s, &names, 8);         /* 19 mov rcx, names */
    s = camera_hold_put(s, name, sizeof name);
    s = camera_hold_put(s, camera_aim_code, sizeof camera_aim_code);
    *s++ = 0x59; *s++ = 0x5a;                                            /* done: pop rcx; pop rdx */
    return camera_hold_back(s, back);
}
