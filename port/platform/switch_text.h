/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TLG_SWITCH_TEXT_H
#define TLG_SWITCH_TEXT_H
#include <stdlib.h>
/* The one place in the program that reads a TLG_* switch from the environment (tests/test_switches_doc.py). `index` is the place of the
 * name in arico/diag/switch_names.inc, so a name that is not listed cannot be read. Use it through Core::Diag in C++
 * (arico/diag/switch_reader.h) and through switches.h in C and in platform/. The text as set now, or NULL when the switch does not exist. */
#ifndef __cplusplus
static
#endif
inline const char *switch_text(int index) {
    static const char *const names[] = {
#define TLG_SWITCH(name) "TLG_" #name,
#include "../arico/diag/switch_names.inc"
#undef TLG_SWITCH
    };
    return getenv(names[index]);
}
#endif
