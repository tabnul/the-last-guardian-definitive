// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/binding/game_image.h"

#ifdef TLG_PORT
#include "tlg_fault_recover.h" // sigjmp_buf, tlg_setjmp, runtime_fault_recover
#endif
#include "platform/native_linux.h" // Linux side of the Windows calls (empty on Windows)

namespace Core::NativeDraw {

namespace {
std::atomic<VAddr> image_base{0};
} // namespace

std::atomic<u64> guarded_faults{};

VAddr ImageBase() {
    return image_base.load(std::memory_order_relaxed);
}

void SetImageBase(VAddr base) {
    image_base.store(base, std::memory_order_relaxed);
}

DeviceAddresses ResolveDevice() {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    DeviceAddresses d;
    if (base == 0) {
        return d;
    }
    const auto rt = [&](u64 address) { return base + address - 0x1000000; };
    d.device = Rd<u64>(rt(0x6b03558));
    d.topology_table = rt(0x25e0810);
    d.depth_stencil_table = rt(0x25e07e0);
    return d;
}

/// Runs a record builder with a guard: the engine's objects are read without knowing which entries are valid, and a stale
/// entry that looks like a pointer must not take the game down. A fault ends the build (no record is made).
#if defined(TLG_PORT)
// tlg-native: the port's exception handler does not give a fault inside its own module to a structured handler: it resumes the thread at the
// recovery point of runtime_fault_recover (the same mechanism the port's draw preparation used for speculative guest memory reads).
__declspec(noinline) u64 RunGuarded(GuardedThunk thunk, void* argument, bool* faulted) {
    sigjmp_buf recovery;
    volatile u64 result = 0;
    if (tlg_setjmp(recovery) == 0) {
        runtime_fault_recover = &recovery;
        result = thunk(argument);
        runtime_fault_recover = nullptr;
    } else {
        *faulted = true; // the handler cleared runtime_fault_recover
    }
    return result;
}
#elif defined(_WIN32)
__declspec(noinline) u64 RunGuarded(GuardedThunk thunk, void* argument, bool* faulted) {
    u64 result = 0;
    __try {
        result = thunk(argument);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *faulted = true;
    }
    return result;
}
#else
u64 RunGuarded(GuardedThunk thunk, void* argument, bool*) {
    return thunk(argument);
}
#endif

bool GuardedCall(void (*fn)(void*), void* argument) {
    struct Pack {
        void (*fn)(void*);
        void* argument;
    } pack{fn, argument};
    bool faulted = false;
    RunGuarded(
        [](void* p) -> u64 {
            auto* pack = static_cast<Pack*>(p);
            pack->fn(pack->argument);
            return 0;
        },
        &pack, &faulted);
    return !faulted;
}

} // namespace Core::NativeDraw
