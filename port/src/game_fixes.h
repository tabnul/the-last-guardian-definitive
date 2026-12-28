/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Faults of the game itself, corrected in its code at load (issues 67 to 78 of the fork). Each was read in the
 * machine code of CUSA03745 v01.00; each can be left out on its own (native_game_fixes.h: TLG_GAME_FIXES). */
#ifndef TLG_GAME_FIXES_H
#define TLG_GAME_FIXES_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *name;            /* the places of one fix follow each other and are changed all or none */
    uint32_t address;            /* Ghidra number: image offset + 0x1000000 */
    uint8_t length;
    const char *expected;        /* the game's bytes, hexadecimal */
    const char *bytes;           /* the new ones, or NULL: a jump to `piece` */
    const unsigned char *piece;  /* in the code block (game_fixes_code.S) */
    uint8_t call;                /* 1: a call to `piece` in place of a call */
} TlgGameFix;
typedef struct { unsigned fixes, on, off, unfit; char unfit_names[256]; } TlgGameFixReport;

extern const TlgGameFix tlg_game_fixes[];
extern const unsigned tlg_game_fix_places;

/* Bytes of the block to allocate, and of its code part (the rest is data and stays writable). */
size_t tlg_game_fixes_block_size(void);
size_t tlg_game_fixes_code_size(void);
/* Copies the pieces to `block` (page aligned, writable, within 2 GiB of the image), fills in their game addresses and
 * changes the image. `setting`: TLG_GAME_FIXES. A fix whose bytes do not match is left out whole and named in the
 * report. 0: the block is out of reach, nothing changed. The caller makes the code part executable. */
int tlg_game_fixes_apply(unsigned char *image, uint64_t image_size, unsigned char *block, const char *setting,
                         TlgGameFixReport *report);
#endif
