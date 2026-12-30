// tlg: the recovery point for speculative guest memory reads (runtime_memory.c).
#pragma once
#include <csetjmp>
#ifdef _WIN32
// tlg (Windows): no signals. The loader's exception handler resumes the faulting thread
// in tlg_longjmp (src/compat_win.c: no unwinding through the faulting frames).
typedef unsigned long long sigjmp_buf[32];
extern "C" __attribute__((returns_twice)) int tlg_setjmp(sigjmp_buf buffer);
#define sigsetjmp(buffer, save) tlg_setjmp(buffer)
#endif

/// Set while this thread reads guest memory that may be gone: a fault then jumps back here.
extern "C" __thread sigjmp_buf* runtime_fault_recover;
