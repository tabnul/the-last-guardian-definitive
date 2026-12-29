/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TLG_SWITCHES_H
#define TLG_SWITCHES_H
#include <stdlib.h>
#include "switch_text.h"
/* How the C files and platform/ read a TLG_* environment switch. The names come from the same list as the C++ reader's
 * (arico/diag/switch_reader.h): a name that is not in switch_names.inc does not compile. Written without quotes:
 * switch_raw(TLG_PAD_FILE). Unlike the C++ reader nothing is kept here: a caller on a busy path keeps the value itself. */
enum {
#define TLG_SWITCH(name) SWITCH_TLG_##name,
#include "../arico/diag/switch_names.inc"
#undef TLG_SWITCH
    SWITCH_COUNT
};
/* The text as set, or NULL when the switch does not exist. */
#define switch_raw(name) switch_text(SWITCH_##name)
#define switch_set(name) (switch_raw(name) != NULL)
/* Default on: off only when the text starts with '0'. */
#define switch_on(name) (!switch_starts(switch_raw(name), '0'))
/* Default off: on only when the text starts with '1'. */
#define switch_one(name) switch_starts(switch_raw(name), '1')
/* A decimal, 0x or octal number; a text that is no number (also an empty one) is 0. */
#define switch_number(name, by_default) switch_to_number(switch_raw(name), by_default)
static inline int switch_starts(const char *text, char first) { return text && text[0] == first; }
static inline unsigned long switch_to_number(const char *text, unsigned long by_default) {
    return text ? strtoul(text, NULL, 0) : by_default;
}
#endif
