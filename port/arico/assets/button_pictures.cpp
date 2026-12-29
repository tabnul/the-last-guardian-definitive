// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/assets/button_pictures.h"

// The Xbox pictures (scripts/make_xbox_pad.py), embedded: the pad of the button hints and the
// Controls screen.
#ifdef _WIN32
#define TLG_EMBED(name, path) \
    asm(".section .rdata,\"dr\"\n" \
        ".balign 16\n" \
        ".global " #name "\n" #name ":\n" \
        ".incbin \"" path "\"\n" \
        ".global " #name "_end\n" #name "_end:\n" \
        ".text\n");
#else
#define TLG_EMBED(name, path) \
    asm(".section .rodata\n" \
        ".balign 16\n" \
        ".hidden " #name "\n.global " #name "\n" #name ":\n" \
        ".incbin \"" path "\"\n" \
        ".hidden " #name "_end\n.global " #name "_end\n" #name "_end:\n" \
        ".previous\n");
#endif
TLG_EMBED(tlg_pad_xbox_dds, TLG_PAD_XBOX_PATH)
TLG_EMBED(tlg_pad_xbox_controls_dds, TLG_PAD_XBOX_CONTROLS_PATH)
// Keyboard and mouse (issue #136): the Controls screen with the default keys
// (scripts/make_kbm_controls.py).
TLG_EMBED(tlg_pad_kbm_controls_dds, TLG_PAD_KBM_CONTROLS_PATH)
// Both Controls screens for after the boy got the mirror.
TLG_EMBED(tlg_pad_xbox_controls_mirror_dds, TLG_PAD_XBOX_CONTROLS_MIRROR_PATH)
TLG_EMBED(tlg_pad_kbm_controls_mirror_dds, TLG_PAD_KBM_CONTROLS_MIRROR_PATH)
