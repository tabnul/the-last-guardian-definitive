// SPDX-License-Identifier: GPL-2.0-or-later
#include "tools/replay/replay_crash.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <execinfo.h>
#include <unistd.h>
#endif

namespace Core::Replay::Crash {
namespace {

// (written by the main thread, read by whichever thread crashes)
std::atomic<const char*> now{"starting"};
std::atomic<u64> now_block{~0ull}, now_call{0};
std::atomic<bool> told{false};
std::thread::id main_thread;

/// One message, whatever else goes wrong after it. False: another thread is already telling.
bool Tell(const char* what, unsigned long long code, const void* address) {
    if (told.exchange(true)) {
        return false;
    }
    std::fflush(stdout);
    std::fprintf(stderr, "tlg-replay: crashed (%s %#llx, access to %p) ", what, code, address);
    if (now_block == ~0ull) {
        std::fprintf(stderr, "while %s", now.load());
    } else if (now_call != 0) {
        std::fprintf(stderr, "in call %llu (%s), block %llu", static_cast<unsigned long long>(now_call), now.load(), static_cast<unsigned long long>(now_block));
    } else {
        std::fprintf(stderr, "in block %llu (%s)", static_cast<unsigned long long>(now_block), now.load());
    }
    std::fputs(std::this_thread::get_id() == main_thread ? "\n" : "; on a thread of the draw path or the driver: an earlier call can be the cause\n", stderr);
    return true;
}

#ifdef _WIN32
/// The places in the program that led here, for llvm-symbolizer --relative-address
void Stack(CONTEXT context) {
    const HMODULE self = GetModuleHandleW(nullptr);
    std::fputs("  at (offsets in the program: llvm-symbolizer --relative-address --obj=tlg-replay.exe):", stderr);
    for (int depth = 0; depth < 32 && context.Rip != 0; ++depth) {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(context.Rip), &module);
        char name[MAX_PATH] = "?";
        if (module != nullptr && module != self) {
            GetModuleFileNameA(module, name, sizeof(name));
        }
        const char* const slash = std::strrchr(name, '\\');
        std::fprintf(stderr, " %s%s%#llx", module == self ? "" : slash != nullptr ? slash + 1 : name, module == self ? "" : "+",
                     static_cast<unsigned long long>(context.Rip - reinterpret_cast<DWORD64>(module)));
        DWORD64 base = 0;
        if (RUNTIME_FUNCTION* const function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
            void* data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &data, &frame, nullptr);
        } else if (IsBadReadPtr(reinterpret_cast<const void*>(context.Rsp), 8) == 0) { // a function without a frame, or a jump to nowhere
            context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
            context.Rsp += 8;
        } else {
            break;
        }
    }
    std::fputs("\n", stderr);
}

LONG WINAPI Unhandled(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    if (!Tell("exception", r.ExceptionCode, r.NumberParameters >= 2 ? reinterpret_cast<const void*>(r.ExceptionInformation[1]) : nullptr)) {
        Sleep(INFINITE);
    }
    std::fflush(stderr);
    Stack(*e->ContextRecord);
    std::fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 1);
    return EXCEPTION_EXECUTE_HANDLER;
}
#else
void Caught(int signal, siginfo_t* info, void*) {
    if (!Tell("signal", static_cast<unsigned long long>(signal), info->si_addr)) {
        pause();
    }
    std::fflush(stderr);
    void* places[32];
    backtrace_symbols_fd(places, backtrace(places, 32), 2);
    _exit(1);
}
#endif

/// abort(): a failed ASSERT of the draw path, or a C++ exception nobody caught
void Aborted(int) {
    if (Tell("abort", 0, nullptr)) {
        std::fflush(stderr);
#ifdef _WIN32
        CONTEXT here;
        RtlCaptureContext(&here);
        Stack(here);
        std::fflush(stderr);
#endif
    }
    std::_Exit(1);
}

} // namespace

void Catch() {
    main_thread = std::this_thread::get_id();
#ifdef _WIN32
    SetUnhandledExceptionFilter(Unhandled);
#else
    struct sigaction action {};
    action.sa_sigaction = Caught, action.sa_flags = SA_SIGINFO;
    for (const int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) {
        sigaction(signal, &action, nullptr);
    }
#endif
    std::signal(SIGABRT, Aborted);
}
void At(u64 block, const char* name, u64 call) { now = name, now_block = block, now_call = call; }
void At(const char* what) { now = what, now_block = ~0ull, now_call = 0; }

} // namespace Core::Replay::Crash
