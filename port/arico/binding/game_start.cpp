// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/binding/game_start.h"
#include "arico/binding/native_hooks.h"

extern "C" int tlggpu_install_hooks(uintptr_t image_base, uint64_t image_size) {
    return Core::GuestHooks::InstallForEboot(image_base, image_size) ? 1 : 0;
}
