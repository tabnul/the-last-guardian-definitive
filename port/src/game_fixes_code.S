/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The code of the game fixes (game_fixes.c: what each one corrects and where it goes in). Each piece
 * replaces a few instructions of the game: it runs them corrected and jumps back. The whole block is
 * copied next to the game image at load; addresses of the game are Ghidra numbers (image + 0x1000000)
 * and their rel32 fields are filled in then (tlg_game_fixes_relocs). The last page is data (writable).
 * The game's code uses the System V registers; a piece changes only registers the game sets again
 * before it reads them, or saves them. Pieces inside functions without a frame do not touch the stack. */
#ifdef _WIN32
#define CODE_SECTION .section .rdata,"dr"
#define RELOC_SECTION .section .rdata$tlgfix,"dr"
#else
#define CODE_SECTION .section .rodata
#define RELOC_SECTION .section .rodata.tlgfix,"a"
#endif

    .intel_syntax noprefix

RELOC_SECTION
    .balign 4
    .globl tlg_game_fixes_relocs
tlg_game_fixes_relocs:
CODE_SECTION
    .balign 4096
    .globl tlg_game_fixes_code
tlg_game_fixes_code:

.macro GAME_REL32 address
9999:
    .long (\address) - 0x1000000
RELOC_SECTION
    .long 9999b - tlg_game_fixes_code
CODE_SECTION
.endm
.macro GAME_JMP address
    .byte 0xe9
    GAME_REL32 \address
.endm
.macro GAME_CALL address
    .byte 0xe8
    GAME_REL32 \address
.endm
/* jump if above, above or equal, not equal, equal */
.macro GAME_JA address
    .byte 0x0f, 0x87
    GAME_REL32 \address
.endm
.macro GAME_JAE address
    .byte 0x0f, 0x83
    GAME_REL32 \address
.endm
.macro GAME_JNE address
    .byte 0x0f, 0x85
    GAME_REL32 \address
.endm
.macro GAME_JE address
    .byte 0x0f, 0x84
    GAME_REL32 \address
.endm
.macro PIECE name
    .balign 16, 0xcc
    .globl tlg_fix_\name
tlg_fix_\name:
.endm

/* ---- 69 bird-gaze: 0154ba00. ecx = target z, eax = target x, xmm1 = target y + 1; own place at rbp - 0xd0 */
PIECE bird_gaze_xz
    vmovd xmm2, ecx
    vmovd xmm3, eax
    vsubss xmm2, xmm2, dword ptr [rbp - 0xc8]
    vsubss xmm3, xmm3, dword ptr [rbp - 0xd0]
    GAME_JMP 0x0154be60
PIECE bird_gaze_y
    vsubss xmm1, xmm1, dword ptr [rbp - 0xcc]
    vmulss xmm1, xmm1, xmm1
    mov dword ptr [r13 + 0x448], ecx
    GAME_JMP 0x0154be87

/* ---- 70 layer-order: 01e05330. r15 = the parts of this kind (0x38 each), rbp - 0x144 = this part's number */
PIECE layer_order
    mov ecx, dword ptr [rbp - 0x144]
    imul rcx, rcx, 0x38
    mov rcx, qword ptr [r15 + rcx + 0x18]
    mov eax, dword ptr [rbp - 0x148]
    GAME_JMP 0x01e06a70

/* ---- 71 generator-release: 01bc4950. The object whose reference is given back is forgotten too */
PIECE generator_release
    mov r14, qword ptr [r15 + 0x88]
    mov qword ptr [r15 + 0x88], 0
    GAME_JMP 0x01bc4a6d

/* ---- 72 gaze-ease: 0222ff00. xmm3 = the eased value: held at 1, not set to 1 at the first step */
PIECE gaze_ease
    vucomiss xmm3, dword ptr [rip + one]
    GAME_JAE 0x0222ffae
    GAME_JMP 0x0222ffa5

/* ---- 72 foot-ground: 020ecb80. ebx = the name of the ground object now, r12d = the shared stored one,
 * rsp + 0xa0 = the foot. Each foot compares with its own last name: the shared one is already the new one
 * when the second foot looks */
PIECE foot_ground
    lea rcx, [rip + foot_owner]
    cmp qword ptr [rcx], r13
    je 1f
    mov qword ptr [rcx], r13
    mov dword ptr [rcx + 8], r12d
    mov dword ptr [rcx + 12], r12d
1:  mov rax, qword ptr [rsp + 0xa0]
    and eax, 1
    mov edx, dword ptr [rcx + rax * 4 + 8]
    mov dword ptr [rcx + rax * 4 + 8], ebx
    cmp edx, ebx
    GAME_JNE 0x020eefc0
    GAME_JMP 0x020eef50

/* ---- 72 call-hands: 01ff91f0. rbp - 0xe8 = the hand; the eased twist is kept per hand, not in one word for both */
PIECE call_hands_read
    push rax
    push rcx
    mov rax, qword ptr [rbp - 0xe8]
    and eax, 1
    lea rcx, [rip + hand_twist]
    vmulss xmm4, xmm4, dword ptr [rcx + rax * 4]
    pop rcx
    pop rax
    GAME_JMP 0x01ff96c9
PIECE call_hands_write
    push rax
    push rcx
    mov rax, qword ptr [rbp - 0xe8]
    and eax, 1
    lea rcx, [rip + hand_twist]
    vmovss dword ptr [rcx + rax * 4], xmm1
    pop rcx
    pop rax
    GAME_JMP 0x01ff98a6

/* ---- 72 spring-limit: 0207f680 (no frame). xmm0, xmm7, xmm6 = the new place, xmm10, xmm11, xmm9 = the anchor,
 * rsp - 8 = the longest distance: the offset is shortened to it along its own direction; the rest of the function */
PIECE spring_limit
    vmovss xmm4, dword ptr [rsp - 8]
    vsubss xmm0, xmm0, xmm10
    vsubss xmm1, xmm7, xmm11
    vsubss xmm2, xmm6, xmm9
    vmulss xmm3, xmm0, xmm0
    vmulss xmm5, xmm1, xmm1
    vaddss xmm3, xmm3, xmm5
    vmulss xmm5, xmm2, xmm2
    vaddss xmm3, xmm3, xmm5
    vsqrtss xmm3, xmm3, xmm3
    vucomiss xmm3, xmm4
    jbe 1f
    vdivss xmm4, xmm4, xmm3
    vmulss xmm0, xmm0, xmm4
    vmulss xmm1, xmm1, xmm4
    vmulss xmm2, xmm2, xmm4
1:  mov dword ptr [rsi + 0xc], eax
    vmovss dword ptr [rsi], xmm0
    vmovss dword ptr [rsi + 4], xmm1
    vmovss dword ptr [rsi + 8], xmm2
    ret

/* ---- 72 body-ik-blend: 0205f6a0. The two values the blend leaves out (+ 0x5b0, + 0x5e8), weights xmm3 and xmm2 */
PIECE body_ik_blend
    vmulss xmm0, xmm3, dword ptr [r12 + 0xc10]
    vmulss xmm1, xmm2, dword ptr [r12 + 0x11e0]
    vaddss xmm0, xmm1, xmm0
    vmovss dword ptr [rbx + 0x5b0], xmm0
    vmulss xmm0, xmm3, dword ptr [r12 + 0xc48]
    vmulss xmm1, xmm2, dword ptr [r12 + 0x1218]
    vaddss xmm0, xmm1, xmm0
    vmovss dword ptr [rbx + 0x5e8], xmm0
    vmulss xmm0, xmm3, dword ptr [r12 + 0xc80]
    GAME_JMP 0x0205fbbe

/* The same function for the other hand's body (0239b560): its values lie elsewhere */
PIECE body_ik_blend_b
    vmulss xmm0, xmm3, dword ptr [r12 + 0xbf0]
    vmulss xmm1, xmm2, dword ptr [r12 + 0x11c0]
    vaddss xmm0, xmm1, xmm0
    vmovss dword ptr [rbx + 0x5b0], xmm0
    vmulss xmm0, xmm3, dword ptr [r12 + 0xc28]
    vmulss xmm1, xmm2, dword ptr [r12 + 0x11f8]
    vaddss xmm0, xmm1, xmm0
    vmovss dword ptr [rbx + 0x5e8], xmm0
    vmulss xmm0, xmm3, dword ptr [r12 + 0xc60]
    GAME_JMP 0x0239ba7e

/* ---- 72 aim-pitch: called in place of atan2f(height, distance squared) in 0236e150 and 01ff2e70 */
PIECE aim_pitch
    vsqrtss xmm1, xmm1, xmm1
    GAME_JMP 0x024bda18

/* ---- 72 ragdoll-chain: 01e27080. rsp + 0x260 = the chain's bone numbers, r15 = place in it + 1, rsp + 0x58 = the
 * reference bones (+ 0x30, 0x40 each): the bone of the chain, not the bone with the number of the place */
PIECE ragdoll_chain
    mov rax, qword ptr [rsp + 0x260]
    movsxd r14, dword ptr [rax + r15 * 4 - 4]
    shl r14, 6
    add r14, qword ptr [rsp + 0x58]
    vmovups ymm0, ymmword ptr [r14 - 0x30]
    GAME_JMP 0x01e2763b

/* ---- 73 fork-distance: 013bf2e0. rbx = an edge, r11 = the best one so far: the first edge was taken without being
 * measured, so the second always replaced it. An edge without a node at one end is taken only when there is no other */
PIECE fork_distance
    cmp qword ptr [rbx + 0x238], 0
    je 1f
    cmp qword ptr [rbx + 0x240], 0
    je 1f
    GAME_JMP 0x013bf4b1
1:  test r11, r11
    GAME_JNE 0x013bf630
    GAME_JMP 0x013bf624

/* ---- 73 fork-walk: 013c1230. rsi = the chosen edge, rbx = the node the walk stands on: rax = that node, rbx = the
 * other end of the chosen edge (the scan left the last candidate's far end in rbx) */
PIECE fork_walk
    mov rcx, qword ptr [rsi + 0x238]
    mov rax, rbx
    cmp rcx, rbx
    mov rbx, rcx
    jne 1f
    mov rbx, qword ptr [rsi + 0x240]
1:  GAME_JMP 0x013c190a

/* ---- 73 run-to-item: called in 0146a620 (r15 = the boy) and 01463200 (rax) in place of a turn by three angles that are
 * really the place (+ 0x120): the forward direction of the rotation in the world (+ 0x140) into rdi */
PIECE run_to_item
    lea rsi, [r15 + 0x140]
    GAME_JMP 0x01372f50
PIECE run_to_trico
    lea rsi, [rax + 0x140]
    GAME_JMP 0x01372f50

/* ---- 73 fish-radius: 01567740. The radius of the first volume */
PIECE fish_radius
    vmovss xmm12, dword ptr [r13 + 0x10]
    GAME_JMP 0x01567e10

/* ---- 73 nearest-exclude: 01579360. rax = the objects, rsi + 8 = the excluded ones; xmm0 = the distance of object 0,
 * the first best: endless when it is excluded */
PIECE nearest_exclude
    vandnps xmm0, xmm0, xmm1
    mov rcx, qword ptr [rsi + 8]
    mov edx, dword ptr [rcx + 8]
    test edx, edx
    je 3f
    mov rcx, qword ptr [rcx]
    mov rdi, qword ptr [rax]
    mov rdi, qword ptr [rdi]
1:  cmp qword ptr [rcx], rdi
    je 2f
    add rcx, 8
    dec edx
    jne 1b
    jmp 3f
2:  vmovss xmm0, dword ptr [rip + float_max]
3:  GAME_JMP 0x015794e0

/* ---- 73 gaze-point: 01431ae0. The point the search found also goes where the check behind it reads it (+ 0x840) */
PIECE gaze_point_a
    mov dword ptr [r12 + 0x7ec], eax
    mov dword ptr [r12 + 0x840], edx
    mov dword ptr [r12 + 0x844], esi
    vmovss dword ptr [r12 + 0x848], xmm0
    mov dword ptr [r12 + 0x84c], eax
    GAME_JMP 0x01435a45
PIECE gaze_point_b
    mov dword ptr [r12 + 0x7ec], r8d
    vmovss dword ptr [r12 + 0x840], xmm0
    vmovss dword ptr [r12 + 0x844], xmm1
    vmovss dword ptr [r12 + 0x848], xmm2
    mov dword ptr [r12 + 0x84c], r8d
    GAME_JMP 0x01435b48

/* ---- 73 turn-ahead: 0159a0f0. rdi, r15d = the reference direction, 0 until the first piece past the start set it */
PIECE turn_ahead
    test rdi, rdi
    GAME_JNE 0x0159a270
    test r15d, r15d
    GAME_JNE 0x0159a270
    GAME_JMP 0x0159a1ca

/* ---- 73 curve-check: 0159a690. xmm4 = the distance, xmm1 = the far end of the window: beyond it the radii are only
 * gathered (the jump that left them out before is gone) */
PIECE curve_check
    vucomiss xmm4, xmm1
    GAME_JA 0x0159a7f9
    vucomiss xmm2, dword ptr [rbp - 0x3c]
    GAME_JAE 0x0159a7f9
    GAME_JMP 0x0159a7ec

/* ---- 73 circle-crossing: 01b1a720. xmm2 = the way from the outer sample to the circle, r13 = the way walked to the
 * sample before: when the new sample (rbp - 0xb0) is the outer one, the rest of the step (rbp - 0x124) counts */
PIECE circle_way
    lea rax, [rbp - 0xb0]
    cmp qword ptr [rbp - 0x138], rax
    jne 1f
    vmovss xmm0, dword ptr [rbp - 0x124]
    vsubss xmm2, xmm0, xmm2
1:  vaddss xmm0, xmm2, dword ptr [r13]
    GAME_JMP 0x01b1afce

/* ---- 74 height-lerp: 0198e3f0. xmm9 = the fraction between columns, xmm0 between rows: the two are used the other way
 * round. No flags change here (a cmovl follows) */
PIECE height_lerp
    vxorps xmm8, xmm8, xmm8
    vmovaps xmm11, xmm9
    vmovaps xmm9, xmm0
    GAME_JMP 0x0198e655

/* ---- 74 colour-alpha: 01cc1db0 (no frame). The alpha of the first key's colour, kept in r9d (free here) */
PIECE colour_alpha
    mov rax, qword ptr [rdi + 0x50]
    mov r8, qword ptr [rdi + 0x68]
    movzx r9d, byte ptr [rax + rcx * 8 + 3]
    GAME_JMP 0x01cc1f71

/* ---- 74 contact-second: 01f98080. The key and mask of the second body (rbp - 0xb8), as the game makes them for the
 * first: + 0x5c, + 0x60; one bit more by the kind at [+ 0x68] + 0x80 */
PIECE contact_second
    mov r8, qword ptr [rbp - 0xb8]
    mov eax, dword ptr [r8 + 0x5c]
    mov r9d, dword ptr [r8 + 0x60]
    shl r9, 32
    or rax, r9
    mov qword ptr [rbp - 0x1b0], rax
    movabs r10, 0xffffffff00000000
    mov r8, qword ptr [r8 + 0x68]
    test r8, r8
    je 9f
    mov r8d, dword ptr [r8 + 0x80]
    cmp r8d, 5
    je 1f
    cmp r8d, 6
    je 2f
    cmp r8d, 7
    je 3f
    cmp r8d, 8
    je 4f
    cmp r8d, 0x1f4
    jne 9f
    add r10, 0xc0
    jmp 9f
1:  add r10, 0x40
    jmp 9f
2:  add r10, 0x800
    jmp 9f
3:  add r10, 0x200
    jmp 9f
4:  add r10, 0x1000
9:  mov qword ptr [rbp - 0x1a8], r10
    GAME_JMP 0x01f98539

/* ---- 74 spear-triangle, spear-limit: 01aa06d0. xmm3 = u, xmm2 = v of the hit; rbp - 0x1a0 = the spears by distance
 * (number, distance), the farthest first */
PIECE spear_triangle
    vaddss xmm0, xmm2, xmm3
    vucomiss xmm0, dword ptr [rip + one]
    GAME_JA 0x01aa4700
    GAME_JMP 0x01aa4662
PIECE spear_limit
    mov rcx, qword ptr [rbp - 0x1a0]
    lea eax, [rbx - 1]
    mov eax, dword ptr [rcx + rax * 8]
    mov rcx, qword ptr [r12]
    GAME_JMP 0x01aa3d57

/* ---- 74 fade-key: 011d1410. esi = the kind, r12d = the key: for the kinds 0x44, 0x45, 0x48, 0x49 its low half is
 * replaced by the sound's number, here before the search for a running fade (the later place is jumped over) */
PIECE fade_key
    lea edx, [rsi - 0x44]
    cmp edx, 5
    ja 3f
    mov ecx, 0x33
    bt ecx, edx
    jae 3f
    mov rcx, qword ptr [r14 + 0x4c8]
    mov rcx, qword ptr [rcx + 0x10]
    movzx edx, r12w
1:  test rcx, rcx
    GAME_JE 0x011d18c5
    cmp dword ptr [rcx + 0x38], edx
    je 2f
    mov rcx, qword ptr [rcx]
    mov rcx, qword ptr [rcx + 0x10]
    jmp 1b
2:  movzx edx, word ptr [rcx + 0x42]
    and r12d, 0xffff0000
    or r12d, edx
3:  mov rcx, qword ptr [r14 + 0x4e8]
    GAME_JMP 0x011d144a

/* ---- 75 hidden-particles: 019f3790. The number of visible particles of a list starts at 0 */
PIECE hidden_particles
    mov r9d, dword ptr [rax + rcx * 8 + 8]
    mov r11d, dword ptr [rdi + 0x10]
    mov dword ptr [rax + r11 * 4 + 0x30], 0
    GAME_JMP 0x019f4078

/* ---- 75 second-touch: 01d2eaf0 (no frame). rcx = this pad's place in the table */
PIECE second_touch
    mov word ptr [rsi + rcx + 0xc7e], 0
    mov word ptr [rbp], 0
    mov word ptr [rsi + rcx + 0xc80], 0
    mov word ptr [rsi + rcx + 0xc7a], 0
    mov byte ptr [rsi + rcx + 0xc82], 0xff
    mov byte ptr [rsi + rcx + 0xc7c], 0xff
    GAME_JMP 0x01d2ef48

/* ---- 75 mesh-list-leak: 01f842f0. r15 = the header: its list (new[]) goes first, then the header itself */
PIECE mesh_list_leak
    mov rdi, qword ptr [r15 + 8]
    GAME_CALL 0x024bd9f8
    mov rdi, r15
    GAME_CALL 0x024bd8a8
    GAME_JMP 0x01f843af

/* ---- 77 mission-timer: 01984940. The timer found is started again and that is all: no second one is added */
PIECE mission_timer
    mov dword ptr [rcx + rax + 8], r13d
    mov ecx, r15d
    shl rcx, 5
    .byte 0x48, 0x8d, 0x15 /* lea rdx, [the name table] */
    GAME_REL32 0x02716230
    GAME_JMP 0x01984ba1

/* ---- 77 pan-lerp: 011b54e0 (no frame). 14 bits: the low 6 are the fraction, not the low 8 */
PIECE pan_lerp
    movzx ecx, al
    and ecx, 0x3f
    shl ecx, 2
    shr eax, 6
    sub edx, ecx
    GAME_JMP 0x011b5503

/* ---- 78 four-sided-face: 0128c780. ebx faces of 0x60 bytes at [r14 + r12 * 8], a face with a fourth corner (+ 0x40)
 * gives two triangles: room for them, each triangle its own place, and the count of what was written at the end */
PIECE quad_room
    mov dword ptr [rsp + 0x34], ebx
    mov esi, ebx
    test ebx, ebx
    je 3f
    mov rax, qword ptr [r14 + r12 * 8]
    mov ecx, ebx
1:  cmp dword ptr [rax + 0x40], 0
    je 2f
    inc esi
2:  add rax, 0x60
    dec ecx
    jne 1b
3:  GAME_JMP 0x0128cc47
PIECE quad_next
    mov rdi, qword ptr [rsp + 0x78]
    inc qword ptr [rsp + 0x58]
    inc dword ptr [rsp + 0x38]
    GAME_JMP 0x0128cf85
PIECE quad_count
    mov r15d, edx
    mov rax, qword ptr [rsp + 0x50]
    mov dword ptr [rax + 8], edx
    GAME_JMP 0x0128cfb0

    .balign 4
one:
    .float 1.0
float_max:
    .long 0x7f7fffff

/* The data page */
    .balign 4096
    .globl tlg_game_fixes_data
tlg_game_fixes_data:
foot_owner:                 /* 72 foot-ground: the character, then the last ground name of each foot */
    .quad 0
    .long 0, 0
hand_twist:                 /* 72 call-hands */
    .float 0.0, 0.0
    .balign 4096
    .globl tlg_game_fixes_end
tlg_game_fixes_end:

RELOC_SECTION
    .globl tlg_game_fixes_relocs_end
tlg_game_fixes_relocs_end:
    .att_syntax prefix
#ifndef _WIN32
    .section .note.GNU-stack,"",@progbits
#endif
