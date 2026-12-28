/* SPDX-License-Identifier: GPL-2.0-or-later */
/* TLG_GAME_FIXES: the faults of the game itself that the port corrects (src/game_fixes.c, its list of names).
 * unset: all on; 0: all off; a list of names with a minus in front leaves those out, for example
 * TLG_GAME_FIXES=-bird-gaze,-gaze-ease. The new engine's own copies of game functions ask here too. */
#ifndef TLG_GAME_FIX_SWITCH_H
#define TLG_GAME_FIX_SWITCH_H
#include <stdlib.h>
#include <string.h>

static inline int tlg_game_fix_listed(const char *setting, const char *name) {
    if (!setting || !*setting) return 1;
    if (setting[0] == '0' && !setting[1]) return 0;
    const size_t length = strlen(name);
    for (const char *at = setting; *at;) {
        const size_t word = strcspn(at, ", ");
        if (word == length + 1 && at[0] == '-' && !memcmp(at + 1, name, length)) return 0;
        at += word;
        at += strspn(at, ", ");
    }
    return 1;
}
static inline int tlg_game_fix_on(const char *name) { return tlg_game_fix_listed(getenv("TLG_GAME_FIXES"), name); }
#endif
