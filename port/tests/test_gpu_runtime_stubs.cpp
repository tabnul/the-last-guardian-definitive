// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdlib>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <setjmp.h>
#include "tlg_toggles.h"  // the declarations these stubs must match (sigjmp_buf on Windows too)
// Renderer tests have no guest process. Clock/host-thread services work; guest accesses abort.
extern "C" {
__thread sigjmp_buf* runtime_fault_recover = nullptr;
std::uint64_t runtime_disabled_optimizations = 0;
std::uint64_t runtime_disabled_optimizations2 = 0;
void runtime_report(void) {}
uint64_t runtime_tsc_frequency() { return 1000000000; }
int runtime_file_translate(const char*, char*, size_t) { std::abort(); }
uint64_t runtime_memory_clamp(uintptr_t, uint64_t) { std::abort(); }
uint64_t runtime_process_time_us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int runtime_memory_region(uintptr_t, uintptr_t*, uintptr_t*, int*) { std::abort(); }
void runtime_memory_set_gpu_hooks(void (*)(uintptr_t, uint64_t),
    void (*)(uintptr_t, uint64_t), void (*)(uintptr_t, uint64_t)) { std::abort(); }
void runtime_thread_attach_host(const char*) {}
void runtime_memory_gpu_protect(uintptr_t, uint64_t, int, int) { std::abort(); }
void runtime_memory_describe(uintptr_t, char*, size_t) { std::abort(); }
void runtime_restart() { std::abort(); }
void runtime_set_timeline_hooks(const void*) {} // the frame timeline's guest waits (src/runtime.h): no guest threads here
size_t runtime_thread_names(uint64_t*, char (*)[32], size_t) { return 0; } // the frame timeline's thread names: no guest threads here
uint64_t runtime_process_time_counter() { return runtime_process_time_us() * 1000; }
int32_t* runtime_errno() { std::abort(); }
int runtime_memory_write_backing(uintptr_t, const void*, uint64_t) { std::abort(); }
int runtime_memory_read_backing(uintptr_t, void*, uint64_t) { std::abort(); }
int64_t runtime_memory_pool_ram(uint64_t*) { return -1; }
uint32_t runtime_thread_tcb_offset(void) { std::abort(); } // new engine: guest thread block (no guest threads here)
int runtime_memory_backing_window(uintptr_t, uint64_t, void**, uint64_t*, uint64_t*) { return 0; } // new engine host import: no guest memory
void tlg_pad_timeline(const char*) {} // src/runtime_pad.c: the pad timeline
// new engine GPU pool (Linux, src/runtime.h): no guest memory, so no pool
int runtime_memory_set_pool_provider(int (*)(uint64_t, uint64_t), int) { return -1; }
int runtime_memory_pool_is_gpu(uint64_t* exec_dropped) { if (exec_dropped) *exec_dropped = 0; return 0; }
uint64_t runtime_memory_gpu_refused(uint64_t* gpu_bytes) { if (gpu_bytes) *gpu_bytes = 0; return 0; }
void* runtime_low_map(size_t, int) { std::abort(); }
void* runtime_texture_window(size_t* size) { *size = 0; return nullptr; }
// The PC Settings row in the game's Options menu (src/probe.c): no game menu here.
void tlg_door_closed(void) {}
void tlg_door_menu_gone(void) {}
int tlg_door_label(float*, float*, int*) { return 0; }
}

