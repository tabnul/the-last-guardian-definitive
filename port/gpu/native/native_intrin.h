// SPDX-License-Identifier: GPL-2.0-or-later
// <intrin.h> for the engine ownership code on every host. Windows: the compiler's own <intrin.h>, unchanged. Linux (GCC/Clang): the x86
// intrinsics, plus __readgsqword, which only MSVC-compatible compilers provide. On Linux the runtime points the GS base at the guest TCB
// itself and the TCB's first word holds its own address (runtime_thread.c, attach/set_gs), so runtime_thread_tcb_offset() is 0 there and
// __readgsqword(0) is the TCB: the same load the game's own code does (`mov reg, gs:[0]`).

#pragma once

#ifdef _WIN32
#include <intrin.h>
#else
#include <x86intrin.h>

static inline unsigned long long __readgsqword(unsigned long offset) {
    unsigned long long value;
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(value) : "r"(offset));
    return value;
}
#endif
