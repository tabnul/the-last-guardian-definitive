/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_MENU_H
#define RUNTIME_MENU_H

#include <stdlib.h>
#include <string.h>

#include "platform/switches.h"

/* Menu policy only. Never use this to remap the gameplay pad's face buttons.
 * Set once at launch; the launcher stores menu_confirm=cross|circle in the ini.
 * Missing/invalid values preserve the existing Cross-confirm behavior. */
static inline int menu_circle_confirm(void) {
    const char *value = switch_raw(TLG_MENU_CONFIRM);
    return value && strcmp(value, "circle") == 0;
}

#endif
