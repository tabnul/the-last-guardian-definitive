/* Minimal x86-64 native loader experiment. Not a PS4 emulator or game port. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <inttypes.h>
#include <cpuid.h>
#include "runtime.h"
#include "runtime_zarchive.h"
#include "cpu_check.h"
#include "isa_rewrite.h"
#include "gpu/tlggpu.h"
#include "input_timing.h"
#if !defined(__x86_64__) || !defined(__GNUC__)
#error This prototype requires x86-64 GCC or Clang (including MinGW).
#endif
#ifdef _WIN32
#include <windows.h>
#include <signal.h>
#include "fault_dispatch_win.h"
#include <dbghelp.h>
#else
#include <sys/mman.h>
#include <malloc.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sched.h>
#include <time.h>
#endif

typedef struct { uint64_t address, size, flags; } Segment;
typedef struct { uint64_t target, kind, value, addend; } Reloc;
static char (*names)[128];
static uint64_t import_count;
static unsigned char *image;
static size_t page_size;
typedef struct { uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module; } LinkedModule;
static LinkedModule modules[16];
static uint64_t module_count;
static int entered_game;
static int gpu_enabled;
static unsigned cpu_missing_sets; /* CPU_SET_* the host lacks; the guest code needs them rewritten */
static IsaTable *isa_table; /* rewritten sites (--isa-rewrite); the fault handlers and the report read it */
#ifndef _WIN32
static uintptr_t guest_code_end; /* end of the image and its stub areas (emulation, red zone); TLG_CLOBBER_RED_ZONE */
#endif
static void isa_report_hook(void) { isa_rewrite_report(isa_table, stdout); }
int vulkan_smoke(void);
/* tlg: shader recipes, gpu/shadps4/video_core/renderer_vulkan/shader_recipe.cpp */
int tlg_import_shaders(const char *cache_dir, const char *recipe_dir);
int tlg_import_shaders_list(const char *cache_dir, const char *recipe_dir, const char *list, const char *game_dir, unsigned part, unsigned parts);
int tlg_compare_meta(const char *dir_a, const char *dir_b);
int tlg_same_permutation(const char *dir_a, const char *dir_b);
int tlg_portable_recipes(const char *recipe_dir, const char *out);
int tlg_keys_from_portable(const char *dir);
int tlg_prebuild(const char *cache_dir, const char *recipe_dir, const char *list, const char *game_dir, unsigned jobs);

/* Stops at a fatal error, also after the GPU threads started: _exit skips the exit handlers and
 * destructors that could hang or crash on those threads and hide this message. */
static void fail(const char *message) {
    fprintf(stderr, "ERROR: %s\n", message);
    fflush(NULL);
    _exit(1);
}
static uint64_t read64(FILE *f) {
    unsigned char b[8];
    if (fread(b, 1, 8, f) != 8) fail("truncated boot file");
    uint64_t n = 0;
    for (int i = 7; i >= 0; --i) n = (n << 8) | b[i];
    return n;
}
static size_t round_page(size_t size) { return (size + page_size - 1) & ~(page_size - 1); }
static void *allocate(size_t size) {
    void *low=runtime_low_map(size,PROT_READ|PROT_WRITE);
    if (low) return low;
#ifdef _WIN32
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fail("VirtualAlloc failed");
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("mmap failed");
#endif
    return p;
}
static void protect(void *p, size_t size, unsigned flags) {
#ifdef _WIN32
    DWORD old, mode = PAGE_NOACCESS;
    if (flags & 1) mode = (flags & 2) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    else if (flags & 2) mode = PAGE_READWRITE;
    else if (flags & 4) mode = PAGE_READONLY;
    if (!VirtualProtect(p, size, mode, &old)) fail("VirtualProtect failed");
    FlushInstructionCache(GetCurrentProcess(), p, size);
#else
    int mode = ((flags & 4) ? PROT_READ : 0) | ((flags & 2) ? PROT_WRITE : 0) | ((flags & 1) ? PROT_EXEC : 0);
    if (mprotect(p, size, mode)) fail("mprotect failed");
#endif
}
static ABI __attribute__((noreturn)) void unresolved(uint32_t id, uintptr_t argument) {
    if (id >= import_count) fail("bad import trap index");
    printf("STOP: first unsupported PS4 import: %s (index %u)\n", names[id], id);
    printf("API: %s\n", runtime_import_name(names[id]));
    printf("Caller return offset: 0x%" PRIxPTR "; first argument: 0x%" PRIxPTR "\n",
           (uintptr_t)__builtin_return_address(0) - (uintptr_t)image, argument);
    uintptr_t caller=(uintptr_t)__builtin_return_address(0)-(uintptr_t)image;
    for (uint64_t m=0;m<module_count;++m)
        if (caller>=modules[m].base && caller-modules[m].base<modules[m].size)
            printf("Caller in linked module %" PRIu64 " (%s): +0x%" PRIxPTR "\n",m,m==0 ? "libc.prx" : "system module",caller-modules[m].base);
    runtime_report();
    puts(entered_game ? "Original guest entry instructions executed; game initialization is incomplete." :
                        "Native libc initialization is incomplete; game entry has not run.");
    fflush(NULL);
    _exit(20); /* no destructors: GPU, audio and guest threads are still running */
}
/* TLG_IMPORT_TRACE=<n>: each import the host runtime resolves goes through a stub that logs the
 * call (name, first four integer arguments, caller offset) for its first n calls, then jumps to
 * the implementation. Shows which system call precedes a guest fault during bring-up. */
static unsigned char *trace_stubs;
static uintptr_t *trace_made;
static uint32_t *trace_counts, trace_limit;
#define TRACE_STUB_SIZE 192
static ABI void trace_import(uint32_t index, const uint64_t *regs) {
    /* regs: rax, r9, r8, rcx, rdx, rsi, rdi, return address */
    if (__atomic_fetch_add(&trace_counts[index], 1, __ATOMIC_RELAXED) >= trace_limit) return;
    fprintf(stderr, "IMPORT %s(%#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ") from +%#" PRIxPTR "\n",
            runtime_import_name(names[index]), regs[6], regs[5], regs[4], regs[3], (uintptr_t)regs[7] - (uintptr_t)image);
}
static uintptr_t trace_stub(uint64_t index, uintptr_t target) {
    if (trace_made[index]) return trace_made[index];
    unsigned char *t = trace_stubs + index * TRACE_STUB_SIZE, *p = t;
    static const unsigned char save[] = {0x57,0x56,0x52,0x51,0x41,0x50,0x41,0x51,0x50, 0x48,0x81,0xec,0x80,0,0,0};
    memcpy(p, save, sizeof(save)); p += sizeof(save);
    for (int x = 0; x < 8; ++x) { unsigned char m[] = {0xf3,0x0f,0x7f,(unsigned char)(0x44|(x<<3)),0x24,(unsigned char)(x*16)}; memcpy(p, m, 6); p += 6; }
    uint32_t id = (uint32_t)index;
    *p++ = 0xbf; memcpy(p, &id, 4); p += 4;
    static const unsigned char lea[] = {0x48,0x8d,0xb4,0x24,0x80,0,0,0};
    memcpy(p, lea, sizeof(lea)); p += sizeof(lea);
    uintptr_t logger = (uintptr_t)trace_import;
    *p++ = 0x48; *p++ = 0xb8; memcpy(p, &logger, 8); p += 8;
    *p++ = 0xff; *p++ = 0xd0;
    for (int x = 0; x < 8; ++x) { unsigned char m[] = {0xf3,0x0f,0x6f,(unsigned char)(0x44|(x<<3)),0x24,(unsigned char)(x*16)}; memcpy(p, m, 6); p += 6; }
    static const unsigned char restore[] = {0x48,0x81,0xc4,0x80,0,0,0, 0x58,0x41,0x59,0x41,0x58,0x59,0x5a,0x5e,0x5f};
    memcpy(p, restore, sizeof(restore)); p += sizeof(restore);
    *p++ = 0x49; *p++ = 0xbb; memcpy(p, &target, 8); p += 8;
    *p++ = 0x41; *p++ = 0xff; *p++ = 0xe3;
    if (p - t > TRACE_STUB_SIZE) fail("trace stub too large");
    return trace_made[index] = (uintptr_t)t;
}
#ifndef _WIN32
/* enter_on_stack(entry, arg0, arg1, stack_top): call entry(arg0,arg1) on a new stack. */
void enter_on_stack(void *entry, void *arg0, void *arg1, void *top);
__asm__(".text\n.globl enter_on_stack\nenter_on_stack:\n"
        " push %rbp\n mov %rsp,%rbp\n and $-16,%rcx\n mov %rcx,%rsp\n"
        " mov %rdi,%rax\n mov %rsi,%rdi\n mov %rdx,%rsi\n call *%rax\n"
        " mov %rbp,%rsp\n pop %rbp\n ret\n");
#endif
static ABI void guest_exit(void) { puts("Runtime: process finalizer callback reached"); }
#ifdef _WIN32
static void describe_address(char *out, size_t size, uintptr_t address) {
    HMODULE module=NULL;
    char name[MAX_PATH]="?";
    int site=isa_table ? isa_rewrite_site_of_stub(isa_table,address) : -1;
    uint64_t rz_site=0;
    int rz=isa_red_zone_site_of_stub(isa_table,address,&rz_site);
    if (site>=0 || (image && address-(uintptr_t)image<0x20000000)) {
        int n=snprintf(out,size,"guest offset 0x%" PRIxPTR,address-(uintptr_t)image);
        if (site>=0 && n>=0 && (size_t)n<size)
            snprintf(out+n,size-n," While emulating site 0x%" PRIx64 " (%s)",isa_table->sites[site].offset,isa_kind_name(isa_table->sites[site].kind));
        else if (rz && n>=0 && (size_t)n<size)
            snprintf(out+n,size-n," (red-zone stub of 0x%" PRIx64 ")",rz_site);
        return;
    }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)address,&module) && module) {
        GetModuleFileNameA(module,name,sizeof(name));
        const char *base=strrchr(name,'\\');
        snprintf(out,size,"%s+0x%" PRIxPTR,base ? base+1 : name,address-(uintptr_t)module);
        return;
    }
    snprintf(out,size,"%p",(void *)address);
}
/* Crash dump files (Windows): user/crashes/crash-<date>-<time>.dmp, written after the text report,
 * small kind (threads, stacks, modules; no game memory). The newest 5 are kept. TLG_MINIDUMP=0: off.
 * dbghelp is loaded at start, not in the crash. Idea from the SotC port (#18, @Oussama268). */
typedef BOOL (WINAPI *MiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                           PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
static MiniDumpWriteDumpFn minidump_write;
static char minidump_dir[600];
enum { MINIDUMP_KEEP = 5 };
static void minidump_setup(void) {
    const char *off=getenv("TLG_MINIDUMP");
    if (off && off[0]=='0') return;
    HMODULE dbghelp=LoadLibraryA("dbghelp.dll");
    if (dbghelp) minidump_write=(MiniDumpWriteDumpFn)(void *)GetProcAddress(dbghelp,"MiniDumpWriteDump");
    if (!minidump_write) { fprintf(stderr,"Runtime: no crash dump files (dbghelp.dll not loaded)\n"); return; }
    snprintf(minidump_dir,sizeof(minidump_dir),"%s/crashes",runtime_file_user_dir());
    /* Keep the newest MINIDUMP_KEEP - 1, so the next crash makes MINIDUMP_KEEP. Names sort by time. */
    char pattern[640], names[64][MAX_PATH];
    int count=0;
    snprintf(pattern,sizeof(pattern),"%s/crash-*.dmp",minidump_dir);
    WIN32_FIND_DATAA found;
    HANDLE find=FindFirstFileA(pattern,&found);
    if (find!=INVALID_HANDLE_VALUE) {
        do if (count<64) snprintf(names[count++],MAX_PATH,"%s",found.cFileName); while (FindNextFileA(find,&found));
        FindClose(find);
    }
    for (int i=1;i<count;++i) for (int j=i;j>0 && strcmp(names[j-1],names[j])>0;--j) {
        char t[MAX_PATH]; memcpy(t,names[j],MAX_PATH); memcpy(names[j],names[j-1],MAX_PATH); memcpy(names[j-1],t,MAX_PATH);
    }
    for (int i=0;i+(MINIDUMP_KEEP-1)<count;++i) {
        char path[900]; snprintf(path,sizeof(path),"%s/%s",minidump_dir,names[i]);
        DeleteFileA(path);
    }
}
static void minidump_save(EXCEPTION_POINTERS *info) {
    if (!minidump_write) return;
    CreateDirectoryA(runtime_file_user_dir(),NULL);
    CreateDirectoryA(minidump_dir,NULL);
    SYSTEMTIME t; GetLocalTime(&t);
    char path[700];
    snprintf(path,sizeof(path),"%s/crash-%04u%02u%02u-%02u%02u%02u.dmp",minidump_dir,
             t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond);
    HANDLE file=CreateFileA(path,GENERIC_WRITE,0,NULL,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,NULL);
    if (file==INVALID_HANDLE_VALUE) { fprintf(stderr,"Fault: crash dump file not written (%lu)\n",GetLastError()); return; }
    MINIDUMP_EXCEPTION_INFORMATION exception={GetCurrentThreadId(),info,FALSE};
    BOOL ok=minidump_write(GetCurrentProcess(),GetCurrentProcessId(),file,
                           (MINIDUMP_TYPE)(MiniDumpNormal|MiniDumpWithThreadInfo|MiniDumpWithUnloadedModules),
                           &exception,NULL,NULL);
    CloseHandle(file);
    if (ok) fprintf(stderr,"Fault: crash dump file %s\n",path);
    else { fprintf(stderr,"Fault: crash dump file failed (%lu)\n",GetLastError()); DeleteFileA(path); }
}
static int fatal_reported;
static DWORD fatal_thread;
static LONG fatal_exception(EXCEPTION_POINTERS *info) {
    if (__atomic_exchange_n(&fatal_reported,1,__ATOMIC_ACQ_REL)) {
        /* Another thread is writing the report: wait, it ends the process. The same thread here
         * means the report itself faulted: end now with what was written, instead of hanging
         * forever. Guard from the SotC port (#141, @Oussama268). */
        if (__atomic_load_n(&fatal_thread,__ATOMIC_ACQUIRE)==GetCurrentThreadId()) {
            fprintf(stderr,"Fault: the crash report faulted itself (exception 0x%08lx); report ends here\n",
                    info->ExceptionRecord->ExceptionCode);
            fflush(NULL);
            TerminateProcess(GetCurrentProcess(),3);
        }
        Sleep(INFINITE);
    }
    __atomic_store_n(&fatal_thread,GetCurrentThreadId(),__ATOMIC_RELEASE);
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    const CONTEXT *c=info->ContextRecord;
    char where[MAX_PATH+64];
    describe_address(where,sizeof(where),(uintptr_t)c->Rip);
    if (record->ExceptionCode==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2)
        fprintf(stderr,"Fault: %s access to %p at %s (thread %lu)\n",
                record->ExceptionInformation[0]==1 ? "write" : record->ExceptionInformation[0]==8 ? "execute" : "read",
                (void *)record->ExceptionInformation[1],where,GetCurrentThreadId());
    else
        fprintf(stderr,"Fault: exception 0x%08lx at %s (thread %lu)\n",record->ExceptionCode,where,GetCurrentThreadId());
    fprintf(stderr,"  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n",
            c->Rax,c->Rbx,c->Rcx,c->Rdx,c->Rsi,c->Rdi,c->Rbp,c->Rsp);
    if (gpu_enabled) tlggpu_dump_guest_writes(info);
    /* rbp chain (guest and host code keep frame pointers). */
    uintptr_t rbp=(uintptr_t)c->Rbp;
    for (int depth=0; depth<24 && rbp; ++depth) {
        uintptr_t frame[2];
        SIZE_T got=0;
        if (!ReadProcessMemory(GetCurrentProcess(),(void *)rbp,frame,sizeof(frame),&got) || got!=sizeof(frame) || frame[0]<=rbp) break;
        describe_address(where,sizeof(where),frame[1]);
        fprintf(stderr,"  #%d %s\n",depth,where);
        rbp=frame[0];
    }
    if (isa_table) isa_rewrite_report(isa_table,stderr);
    fflush(NULL);
    minidump_save(info); /* after the text report: a fault in here still leaves the report */
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(),3);
    return EXCEPTION_CONTINUE_SEARCH;
}
/* CONTEXT <-> IsaRegs (gpr in x86 numbering). */
static void isa_context_regs(CONTEXT *c, IsaRegs *regs, int to_context) {
    DWORD64 *g[16]={&c->Rax,&c->Rcx,&c->Rdx,&c->Rbx,&c->Rsp,&c->Rbp,&c->Rsi,&c->Rdi,
                    &c->R8,&c->R9,&c->R10,&c->R11,&c->R12,&c->R13,&c->R14,&c->R15};
    for (int i=0;i<16;++i) { if (to_context) *g[i]=regs->gpr[i]; else regs->gpr[i]=*g[i]; }
    if (to_context) c->EFlags=(DWORD)regs->rflags; else regs->rflags=c->EFlags;
}
/* TLG_TEST_CRASH=<seconds>: test only, crashes the game on purpose after that many seconds, to check
 * the crash report and the dump file. */
static DWORD WINAPI test_crash_thread(LPVOID arg) {
    Sleep((DWORD)(uintptr_t)arg*1000u);
    fprintf(stderr,"Fault: TLG_TEST_CRASH: crashing on purpose now\n");
    fflush(NULL);
    *(volatile int *)(uintptr_t)8=1;
    return 0;
}
static void test_crash_setup(void) {
    const char *v=getenv("TLG_TEST_CRASH");
    int seconds=v ? atoi(v) : 0;
    if (seconds<=0) return;
    printf("Runtime: TLG_TEST_CRASH: the game will crash on purpose in %d s\n",seconds);
    HANDLE t=CreateThread(NULL,0,test_crash_thread,(LPVOID)(uintptr_t)seconds,0,NULL);
    if (t) CloseHandle(t);
}
static LONG vectored_fault_body(EXCEPTION_POINTERS *info);
/* Faults inside this handler (a GPU page handler that faults, and so on) nest on the same thread's
 * stack: logged at 12 deep, reported as a crash at 24, before the stack runs out with no report at
 * all. Idea from the SotC port (#141, @Oussama268). */
static _Thread_local int fault_depth;
static LONG CALLBACK vectored_fault(EXCEPTION_POINTERS *info) {
    int depth=++fault_depth;
    if (depth==12)
        fprintf(stderr,"Fault: 12 faults nested in the fault handler (exception 0x%08lx, thread %lu)\n",
                info->ExceptionRecord->ExceptionCode,GetCurrentThreadId());
    if (depth>=24) return fatal_exception(info);
    LONG r=vectored_fault_body(info);
    --fault_depth;
    return r;
}
static LONG vectored_fault_body(EXCEPTION_POINTERS *info) {
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    DWORD code=record->ExceptionCode;
    if (code==EXCEPTION_BREAKPOINT && isa_table) {
        /* An int3 ISA site: emulated here; any other breakpoint goes on to the report below. */
        IsaRegs regs;
        uintptr_t rip;
        isa_context_regs(info->ContextRecord,&regs,0);
        if (isa_rewrite_trap(isa_table,(uintptr_t)record->ExceptionAddress,&regs,
                             &info->ContextRecord->FltSave.XmmRegisters[0],&rip)) {
            isa_context_regs(info->ContextRecord,&regs,1);
            info->ContextRecord->Rip=(DWORD64)rip;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2) {
        if (tlg_dispatch_gpu_fault(info,gpu_enabled,tlggpu_handle_fault)==EXCEPTION_CONTINUE_EXECUTION)
            return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code==EXCEPTION_ACCESS_VIOLATION || code==EXCEPTION_ILLEGAL_INSTRUCTION || code==EXCEPTION_PRIV_INSTRUCTION ||
        code==EXCEPTION_STACK_OVERFLOW || code==EXCEPTION_INT_DIVIDE_BY_ZERO || code==EXCEPTION_DATATYPE_MISALIGNMENT) {
        /* Faults in guest code, the loader or the runtime end the process with a report; drivers
         * and system libraries may handle their own exceptions. */
        uintptr_t rip=(uintptr_t)info->ContextRecord->Rip;
        HMODULE self=GetModuleHandleA(NULL), module=NULL;
        int ours=(image && rip-(uintptr_t)image<0x20000000) ||
                 (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)rip,&module) && module==self) ||
                 !module;
        if (ours) return fatal_exception(info);
    }
    /* TLG_STRICT_HANDLES=1: a closed or invalid handle used anywhere is reported (diagnostics). */
    if (code==0xC0000008 /* STATUS_INVALID_HANDLE */) return fatal_exception(info);
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI unhandled_fault(EXCEPTION_POINTERS *info) { return fatal_exception(info); }
/* abort() does not reach the unhandled-exception filter: the CRT ends the process itself. Without
 * this the log keeps whatever was still in its buffer and the report has no cause at all, which is
 * how an uncaught C++ exception or a failed assert looked. */
static void fatal_abort(int sig) {
    (void)sig;
    if (!__atomic_exchange_n(&fatal_reported,1,__ATOMIC_ACQ_REL))
        fprintf(stderr,"Fault: abort() called (thread %lu)\n",GetCurrentThreadId());
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(),3);
}
/* Guest code reads its TCB with `mov reg, gs:[0]` (link_*.py rewrote fs:[0]); on Windows
 * the displacement becomes the TEB TLS slot that holds the guest TCB (runtime_thread.c). */
uint32_t runtime_thread_tcb_offset(void);
static uint64_t patch_tcb_loads(const Segment *segments, uint64_t count) {
    /* gs, REX.W (48/4c), 8b, ModRM mod=00 rm=100 (any register), SIB 25, disp32 0. */
    static const unsigned char zero[4]={0};
    uint32_t displacement=runtime_thread_tcb_offset();
    uint64_t patched=0;
    for (uint64_t s=0;s<count;++s) {
        if (!(segments[s].flags&1) || segments[s].size<9) continue;
        unsigned char *at=image+segments[s].address, *end=at+segments[s].size-9;
        for (; at<=end; ++at)
            if (at[0]==0x65 && (at[1]==0x48 || at[1]==0x4c) && at[2]==0x8b && (at[3]&0xc7)==0x04 && at[4]==0x25 &&
                !memcmp(at+5,zero,4)) { memcpy(at+5,&displacement,4); ++patched; at+=8; }
    }
    return patched;
}
#endif
#ifndef _WIN32
/* ucontext gregs of IsaRegs.gpr (x86 numbering). */
static const int isa_gregs[16]={REG_RAX,REG_RCX,REG_RDX,REG_RBX,REG_RSP,REG_RBP,REG_RSI,REG_RDI,
                                REG_R8,REG_R9,REG_R10,REG_R11,REG_R12,REG_R13,REG_R14,REG_R15};
/* TLG_CLOBBER_RED_ZONE=<bytes> (test, Linux): after each guest fault the handler resolved (GPU page
 * tracking, int3 ISA sites), zero that many bytes below the interrupted rsp, as Windows' exception
 * dispatch overwrites them: reproduces the Windows-only corruption here ("1" = the 128-byte red
 * zone). Over 128 bytes the handler needs an alternate signal stack (the kernel's frame starts 128
 * bytes below rsp): each guest thread gets one; elsewhere the clobber stays at 128. The first
 * distinct guest RIPs are logged. */
static unsigned clobber_red_zone;
static void clobber_thread_init(void) {
    if (clobber_red_zone <= 128) return;
    stack_t ss = {0};
    ss.ss_size = 256 * 1024;
    ss.ss_sp = mmap(NULL, ss.ss_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss.ss_sp != MAP_FAILED) sigaltstack(&ss, NULL);
}
static void clobber_below(ucontext_t *uc) {
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP], rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    if (!clobber_red_zone || rip < (uintptr_t)image || rip >= guest_code_end) return;
    unsigned bytes = clobber_red_zone;
    stack_t current;
    if (bytes > 128 && (sigaltstack(NULL, &current) || !(current.ss_flags & SS_ONSTACK))) bytes = 128;
    memset((void *)(rsp - bytes), 0, bytes);
    static uintptr_t seen[32];
    static unsigned seen_count;
    for (unsigned i = 0; i < seen_count && i < 32; ++i) if (seen[i] == rip) return;
    unsigned slot = __atomic_fetch_add(&seen_count, 1, __ATOMIC_RELAXED);
    if (slot >= 32) return;
    seen[slot] = rip;
    char line[96];
    uint64_t site = 0;
    int in_stub = isa_red_zone_site_of_stub(isa_table, rip, &site);
    int n = snprintf(line, sizeof line, "Test: red zone clobbered (%u bytes) at guest offset 0x%lx%s%lx\n", bytes,
                     (unsigned long)(rip - (uintptr_t)image), in_stub ? ", red-zone stub of 0x" : "", in_stub ? (unsigned long)site : 0ul);
    if (!in_stub) n = snprintf(line, sizeof line, "Test: red zone clobbered (%u bytes) at guest offset 0x%lx\n", bytes,
                               (unsigned long)(rip - (uintptr_t)image));
    if (n > 0) { ssize_t written_ = write(2, line, (size_t)n); (void)written_; }
}
static void fault(int sig, siginfo_t *info, void *context) {
    if (sig == SIGTRAP && isa_table) {
        /* An int3 ISA site (RIP is past the CC byte); any other trap ends in the report below. */
        greg_t *g = ((ucontext_t *)context)->uc_mcontext.gregs;
        IsaRegs regs;
        uintptr_t rip;
        for (int i = 0; i < 16; ++i) regs.gpr[i] = (uint64_t)g[isa_gregs[i]];
        regs.rflags = (uint64_t)g[REG_EFL];
        /* XMM0-15 of the signal frame (FXSAVE layout at 160): an SSE4A site changes one of them,
         * and the kernel restores them on return. */
        unsigned char *fpu = (unsigned char *)((ucontext_t *)context)->uc_mcontext.fpregs;
        if (isa_rewrite_trap(isa_table, (uintptr_t)g[REG_RIP] - 1, &regs, fpu ? fpu + 160 : NULL, &rip)) {
            /* XSAVE frame (FP_XSTATE_MAGIC1): XSTATE_BV bit 1 (SSE) set, or XRSTOR would reset the
             * XMM registers instead of loading the changed ones. XSAVE wrote their real values. */
            uint32_t magic;
            if (fpu && (memcpy(&magic, fpu + 464, 4), magic == 0x46505853u)) fpu[512] |= 2;
            for (int i = 0; i < 16; ++i) g[isa_gregs[i]] = (greg_t)regs.gpr[i];
            g[REG_EFL] = (greg_t)regs.rflags;
            g[REG_RIP] = (greg_t)rip;
            clobber_below(context);
            return;
        }
    }
    /* A speculative guest memory read (GPU draw-preparation workers) failed: resume its recovery
     * point before any readback. With precise readbacks the page may be read-protected because
     * the GPU wrote it; flushing it from a GPU worker waits on that worker's own pipeline
     * (deadlock), while giving up leaves the draw to the GPU thread, which reads it safely. */
    if ((sig == SIGSEGV || sig == SIGBUS) && runtime_fault_recover) {
        sigjmp_buf *recover = runtime_fault_recover;
        runtime_fault_recover = NULL;
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        siglongjmp(*recover, 1);
    }
    /* GPU page tracking (write-protected guest pages) is resolved next. */
    if (gpu_enabled && sig == SIGSEGV && tlggpu_handle_fault(context, info->si_addr)) {
        clobber_below(context);
        return;
    }
    /* The process is terminating: dladdr/snprintf are acceptable here. */
    ucontext_t *uc = context;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    char line[512];
    Dl_info where;
    int site = isa_table ? isa_rewrite_site_of_stub(isa_table, rip) : -1;
    char emulating[64] = "";
    uint64_t rz_site = 0;
    if (site >= 0)
        snprintf(emulating, sizeof(emulating), " While emulating site 0x%" PRIx64 " (%s)",
                 isa_table->sites[site].offset, isa_kind_name(isa_table->sites[site].kind));
    else if (isa_red_zone_site_of_stub(isa_table, rip, &rz_site))
        snprintf(emulating, sizeof(emulating), " (red-zone stub of 0x%" PRIx64 ")", rz_site);
    if (site >= 0 || rip - (uintptr_t)image < 0x10000000)
        snprintf(line, sizeof(line), "Guest fault (signal %d) at guest offset 0x%lx, address %p%s\n",
                 sig, (unsigned long)(rip - (uintptr_t)image), info->si_addr, emulating);
    else if (dladdr((void *)rip, &where) && where.dli_fname)
        snprintf(line, sizeof(line), "Host fault (signal %d) in %s+0x%lx (%s), address %p\n", sig, where.dli_fname,
                 (unsigned long)(rip - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?", info->si_addr);
    else
        snprintf(line, sizeof(line), "Fault (signal %d) at RIP %p, address %p\n", sig, (void *)rip, info->si_addr);
    { ssize_t written_=write(2, line, strlen(line)); (void)written_; }
    if (gpu_enabled) tlggpu_dump_guest_writes(context);
    /* Engine ASSERT (int 0x41): the formatted "file(line): func() ASSERT(cond)" message sits in a
     * stack buffer of the asserting frame; its logger may be null, so print it from here. */
    if (rip - (uintptr_t)image < 0x10000000) {
        unsigned char op[2] = {0};
        struct iovec lo = {op, 2}, ro = {(void *)rip, 2};
        if (process_vm_readv(getpid(), &lo, 1, &ro, 1, 0) == 2 && op[0] == 0xcd && op[1] == 0x41) {
            static char stack[0x4000];
            uintptr_t rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
            struct iovec ls = {stack, sizeof(stack) - 1}, rs = {(void *)rsp, sizeof(stack) - 1};
            ssize_t got = process_vm_readv(getpid(), &ls, 1, &rs, 1, 0);
            for (ssize_t i = 0; got > 0 && i + 8 < got; ++i) {
                if (!memcmp(stack + i, "D:\\trico", 8) || !memcmp(stack + i, "C:\\", 3)) {
                    stack[got] = 0;
                    const char *msg = stack + i;
                    if (strstr(msg, "ASSERT")) {
                        snprintf(line, sizeof(line), "  engine assert: %.400s\n", msg);
                        ssize_t written_=write(2, line, strlen(line)); (void)written_;
                        break;
                    }
                }
            }
        }
    }
    /* Guest call chain: the eboot keeps frame pointers, so follow rbp (reads cannot fault). */
    if (rip - (uintptr_t)image < 0x10000000) {
        uintptr_t rbp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
        static const char *regs[] = {"rax","rbx","rcx","rdx","rsi","rdi","rbp","rsp"};
        const int ids[] = {REG_RAX,REG_RBX,REG_RCX,REG_RDX,REG_RSI,REG_RDI,REG_RBP,REG_RSP};
        for (int r = 0; r < 8; ++r) {
            snprintf(line, sizeof(line), "  %s=%016llx%s", regs[r], (unsigned long long)uc->uc_mcontext.gregs[ids[r]], r == 3 || r == 7 ? "\n" : " ");
            ssize_t written_=write(2, line, strlen(line)); (void)written_;
        }
        {   /* The faulting bytes, so the log names the instruction without the eboot at hand.
             * A short read means the mapping ends inside the window: print what arrived. */
            unsigned char op[16];
            struct iovec lo = {op, sizeof(op)}, ro = {(void *)rip, sizeof(op)};
            ssize_t got = process_vm_readv(getpid(), &lo, 1, &ro, 1, 0);
            if (got > 0) {
                char hex[33];
                for (ssize_t i = 0; i < got && i < 16; ++i) snprintf(hex + i * 2, 3, "%02x", op[i]);
                snprintf(line, sizeof(line), "  insn @0x%lx: %s\n", (unsigned long)(rip - (uintptr_t)image), hex);
                ssize_t written_=write(2, line, strlen(line)); (void)written_;
            }
        }
        {   /* The words each register points at: a NULL field is the usual culprit, and the
             * object is gone once the process dies. Twelve qwords reach the fields a lookup
             * table, a count and a flag sit at. A window that runs off the end of a mapping
             * comes back short rather than failing, so print however many words arrived. */
            static const char *mregs[] = {"rax","rbx","rcx","rdx","rsi","rdi","rbp","rsp","r8","r9","r10","r11","r12","r13","r14","r15"};
            static const int mids[] = {REG_RAX,REG_RBX,REG_RCX,REG_RDX,REG_RSI,REG_RDI,REG_RBP,REG_RSP,
                                       REG_R8,REG_R9,REG_R10,REG_R11,REG_R12,REG_R13,REG_R14,REG_R15};
            for (int r = 0; r < 16; ++r) {
                uintptr_t at = (uintptr_t)uc->uc_mcontext.gregs[mids[r]];
                if (at < 0x10000) continue;
                uint64_t word[12];
                struct iovec lo = {word, sizeof(word)}, ro = {(void *)at, sizeof(word)};
                ssize_t got = process_vm_readv(getpid(), &lo, 1, &ro, 1, 0);
                if (got < 8) continue;   /* unmapped, or less than one whole word to show */
                int nq = (int)got / 8;
                char hex[208];
                for (int i = 0; i < nq; ++i) snprintf(hex + i * 17, 18, "%016llx ", (unsigned long long)word[i]);
                snprintf(line, sizeof(line), "  mem %s=0x%lx: %s\n", mregs[r], (unsigned long)at, hex);
                ssize_t written_=write(2, line, strlen(line)); (void)written_;
            }
        }
        for (int depth = 0; depth < 24 && rbp; ++depth) {
            uintptr_t frame[2];
            struct iovec local = {frame, sizeof(frame)}, remote = {(void *)rbp, sizeof(frame)};
            if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof(frame) || frame[0] <= rbp) break;
            if (frame[1] - (uintptr_t)image < 0x10000000)
                snprintf(line, sizeof(line), "  guest #%d return 0x%lx\n", depth, (unsigned long)(frame[1] - (uintptr_t)image));
            else
                snprintf(line, sizeof(line), "  guest #%d return %p (host)\n", depth, (void *)frame[1]);
            ssize_t written_=write(2, line, strlen(line)); (void)written_;
            rbp = frame[0];
        }
    }
    /* Host call chain (frames with unwind info; guest frames end it). */
    void *frames[32];
    int depth = backtrace(frames, 32);
    for (int i = 2; i < depth; ++i) {
        if (dladdr(frames[i], &where) && where.dli_fname)
            snprintf(line, sizeof(line), "  #%d %s+0x%lx (%s)\n", i, where.dli_fname,
                     (unsigned long)((uintptr_t)frames[i] - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?");
        else
            snprintf(line, sizeof(line), "  #%d %p\n", i, frames[i]);
        ssize_t written_=write(2, line, strlen(line)); (void)written_;
    }
    if (isa_table) { isa_rewrite_report(isa_table, stderr); fflush(stderr); }
    fflush(NULL);   /* the log tail is the crash report: never leave it in a buffer */
    _exit(128 + sig);
}
#endif
#ifndef _WIN32
/* Watchdog: dump RIP and the rbp frame chain of every thread (guest offsets
 * when inside the image). Reads use process_vm_readv so bad frames cannot fault. */
static uintptr_t exe_base;
static void write_hex(char *out, uint64_t v) {
    const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) out[i] = digits[(v >> (60 - i * 4)) & 15];
}
static void dump_frames(ucontext_t *uc) {
    char line[] = "  tid=0000000000000000 rip=0000000000000000 image-relative=0000000000000000 host-relative=0000000000000000\n";
    uintptr_t rip=(uintptr_t)uc->uc_mcontext.gregs[REG_RIP], rbp=(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    uint64_t tid=(uint64_t)gettid();
    /* First argument register: the lock address when a thread waits on a futex. */
    char arg[]="  tid=0000000000000000 rdi=0000000000000000\n";
    write_hex(arg+6,tid); write_hex(arg+27,(uint64_t)uc->uc_mcontext.gregs[REG_RDI]);
    { ssize_t written_=write(2,arg,sizeof(arg)-1); (void)written_; }
    {   /* Thread name (the process is terminating: stdio-free reads are enough). */
        char path[64], name[32]={0};
        snprintf(path,sizeof(path),"/proc/self/task/%lu/comm",(unsigned long)tid);
        int fd=open(path,O_RDONLY);
        if (fd>=0) { ssize_t got=read(fd,name,sizeof(name)-1); (void)got; close(fd); }
        char head[96]; snprintf(head,sizeof(head),"  tid=%lu name=%s",(unsigned long)tid,name[0] ? name : "?\n");
        { ssize_t written_=write(2,head,strlen(head)); (void)written_; }
    }
    for (int depth=0; depth<24; ++depth) {
        write_hex(line+6,tid); write_hex(line+27,rip); write_hex(line+59,rip-(uintptr_t)image); write_hex(line+90,rip-exe_base);
        { ssize_t written_=write(2,line,sizeof(line)-1); (void)written_; }
        Dl_info where;
        if (rip-(uintptr_t)image>=0x10000000 && dladdr((void *)rip,&where) && where.dli_fname) {
            char sym[320];
            const char *file=strrchr(where.dli_fname,'/');
            snprintf(sym,sizeof(sym),"      = %s+0x%lx (%s)\n",file ? file+1 : where.dli_fname,
                     (unsigned long)(rip-(uintptr_t)where.dli_fbase),where.dli_sname ? where.dli_sname : "?");
            ssize_t written_=write(2,sym,strlen(sym)); (void)written_;
        }
        uintptr_t frame[2];
        struct iovec local={frame,sizeof(frame)}, remote={(void *)rbp,sizeof(frame)};
        if (!rbp || process_vm_readv(getpid(),&local,1,&remote,1,0)!=(ssize_t)sizeof(frame)) break;
        if (frame[0]<=rbp) break;
        rbp=frame[0]; rip=frame[1];
    }
}
static void thread_dump(int sig, siginfo_t *info, void *context) { (void)sig; (void)info; dump_frames(context); }
static void dump_all_threads(void *context, const char *head) {
    { ssize_t written_=write(2,head,strlen(head)); (void)written_; }
    dump_frames(context);
    int dir=open("/proc/self/task",O_RDONLY|O_DIRECTORY);
    char buffer[4096];
    long n;
    pid_t self=gettid();
    while (dir>=0 && (n=syscall(SYS_getdents64,dir,buffer,sizeof(buffer)))>0)
        for (long at=0; at<n;) {
            struct { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; } *d=(void *)(buffer+at);
            pid_t tid=(pid_t)strtol(d->name,NULL,10);
            if (tid>0 && tid!=self) { syscall(SYS_tgkill,getpid(),tid,SIGUSR2); usleep(20000); }
            at+=d->reclen;
        }
    if (dir>=0) close(dir);
    usleep(100000);
}
static void watchdog(int sig, siginfo_t *info, void *context) {
    (void)info;
    dump_all_threads(context, "STOP: watchdog timeout; thread stacks:\n");
    _exit(128 + sig);
}
/* kill -USR1 <pid>: dump every thread's stack into the log and keep running (diagnose hangs). */
static void dump_request(int sig, siginfo_t *info, void *context) {
    (void)sig; (void)info;
    dump_all_threads(context, "DUMP: thread stacks on request (SIGUSR1); the game keeps running\n");
    const char tail[]="DUMP: end\n";
    ssize_t written_=write(2,tail,sizeof(tail)-1); (void)written_;
}
#endif
/* Reads up to size bytes of path inside app0 (a folder or a .zar game image); bytes read. */
static size_t app0_read(const char *app0, const char *path, unsigned char *data, size_t size) {
    size_t n=0;
    if (runtime_file_is_archive_name(app0)) {
        ZArchive *archive=zarchive_open(app0);
        if (!archive) return 0;
        const int64_t node=zarchive_find(archive,path);
        if (zarchive_is_file(archive,node)) n=(size_t)zarchive_read(archive,node,0,data,size);
        zarchive_close(archive);
        return n;
    }
    char full[4096];
    snprintf(full,sizeof(full),"%s/%s",app0,path);
    FILE *f=fopen(full,"rb");
    if (!f) return 0;
    n=fread(data,1,size,f); fclose(f);
    return n;
}
/* .zar tools for the launcher (issue #72): list, extract one entry, pack a folder. */
/* Archive paths are short; a truncated name only fails its lookup. GCC cannot see that. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wformat-truncation"
#endif
static int zar_list(const char *archive_path) {
    ZArchive *a=zarchive_open(archive_path);
    if (!a) { fprintf(stderr,"%s: %s\n",archive_path,zarchive_error()); return 1; }
    struct { int64_t node; char path[1024]; } stack[64]; int depth=0;
    stack[depth].node=zarchive_find(a,""); stack[depth++].path[0]=0;
    while (depth) {
        const int64_t node=stack[--depth].node; char base[1024];
        snprintf(base,sizeof(base),"%s",stack[depth].path);
        char name[512]; int is_file;
        for (uint32_t i=0;zarchive_child(a,node,i,name,sizeof(name),&is_file);++i) {
            char full[1024];
            snprintf(full,sizeof(full),"%s%s%s",base,*base?"/":"",name);
            const int64_t child=zarchive_find(a,full);
            if (is_file) printf("F %llu %s\n",(unsigned long long)zarchive_entry_size(a,child),full);
            else {
                printf("D 0 %s\n",full);
                if (depth<64) { stack[depth].node=child; snprintf(stack[depth].path,sizeof(stack[depth].path),"%s",full); ++depth; }
            }
        }
    }
    zarchive_close(a);
    return 0;
}
static int zar_extract(const char *archive_path, const char *entry, const char *out_path) {
    ZArchive *a=zarchive_open(archive_path);
    if (!a) { fprintf(stderr,"%s: %s\n",archive_path,zarchive_error()); return 1; }
    const int64_t node=zarchive_find(a,entry);
    if (!zarchive_is_file(a,node)) { fprintf(stderr,"%s: no file %s\n",archive_path,entry); zarchive_close(a); return 1; }
    FILE *out=fopen(out_path,"wb");
    if (!out) { fprintf(stderr,"cannot create %s\n",out_path); zarchive_close(a); return 1; }
    static unsigned char buffer[1<<20];
    const uint64_t size=zarchive_entry_size(a,node);
    int failed=0;
    for (uint64_t at=0;at<size && !failed;) {
        const uint64_t n=zarchive_read(a,node,at,buffer,sizeof(buffer));
        if (!n || fwrite(buffer,1,(size_t)n,out)!=n) failed=1;
        at+=n;
    }
    if (fclose(out)) failed=1;
    zarchive_close(a);
    if (failed) { remove(out_path); fprintf(stderr,"extract of %s failed\n",entry); return 1; }
    return 0;
}
/* Byte ranges of archive entries for the launcher (the Soundtrack page reads the psarcs inside a
 * .zar): each stdin line "offset length entry" answers an 8-byte little-endian count, then the
 * bytes; a missing entry answers count 0. Ends at end of input. */
#ifdef _WIN32
#include <io.h>
#endif
static int zar_serve(const char *archive_path) {
    ZArchive *a=zarchive_open(archive_path);
    if (!a) { fprintf(stderr,"%s: %s\n",archive_path,zarchive_error()); return 1; }
#ifdef _WIN32
    _setmode(_fileno(stdout),_O_BINARY);
#endif
    static unsigned char buffer[1<<20];
    char line[1200];
    while (fgets(line,sizeof(line),stdin)) {
        unsigned long long offset=0,length=0; int used=0;
        line[strcspn(line,"\r\n")]=0;
        if (sscanf(line,"%llu %llu %n",&offset,&length,&used)<2) break;
        const int64_t node=zarchive_find(a,line+used);
        const uint64_t size=zarchive_is_file(a,node) ? zarchive_entry_size(a,node) : 0;
        uint64_t count=offset<size ? size-offset : 0;
        if (count>length) count=length;
        fwrite(&count,8,1,stdout);
        for (uint64_t at=0;at<count;) {
            uint64_t want=count-at; if (want>sizeof(buffer)) want=sizeof(buffer);
            uint64_t n=zarchive_read(a,node,offset+at,buffer,want);
            if (n<want) memset(buffer+n,0,(size_t)(want-n));
            fwrite(buffer,1,(size_t)want,stdout);
            at+=want;
        }
        fflush(stdout);
    }
    zarchive_close(a);
    return 0;
}
/* param.sfo lookup in app0: string or integer value of key, 0 when absent. */
static int sfo_value(const char *app0, const char *key, char *text, size_t text_size, uint32_t *number) {
    static unsigned char data[65536];
    size_t n=app0_read(app0,"sce_sys/param.sfo",data,sizeof(data));
    if (n<20 || memcmp(data,"\0PSF",4)) return 0;
    uint32_t keys, values, count;
    memcpy(&keys,data+8,4); memcpy(&values,data+12,4); memcpy(&count,data+16,4);
    for (uint32_t i=0;i<count && 20+i*16+16<=n;++i) {
        const unsigned char *e=data+20+i*16;
        uint16_t key_offset, format; uint32_t length, offset;
        memcpy(&key_offset,e,2); memcpy(&format,e+2,2); memcpy(&length,e+4,4); memcpy(&offset,e+12,4);
        if (keys+key_offset>=n || values+offset+length>n || strcmp((const char *)data+keys+key_offset,key)) continue;
        if (format==0x0404 && number && length>=4) { memcpy(number,data+values+offset,4); return 1; }
        if (text && text_size) {
            size_t copy=length<text_size-1 ? length : text_size-1;
            memcpy(text,data+values+offset,copy); text[copy]=0;
        }
        return 1;
    }
    return 0;
}
static int mapped(Segment *segments, uint64_t count, uint64_t address, uint64_t bytes) {
    for (uint64_t i = 0; i < count; ++i)
        if (address >= segments[i].address && bytes <= segments[i].size &&
            address - segments[i].address <= segments[i].size - bytes) return 1;
    return 0;
}
/* HavokScript loadbuffer (0xe7e430, CUSA03745 v01.00): its three callers (file dofile,
 * loadstring, one more) go through the shim, which may log a chunk, append to it or swap it
 * for generated code (gpu/shim/tlg_lua.cpp). */
extern ABI int tlg_lua_load(void *L, void *options, const char *buffer, uint64_t size,
                            const char *name);
extern void tlg_lua_status(uintptr_t original);
static const uint64_t lua_calls[] = {0xd4fe8e, 0xe7e37f, 0xec24bc};
static const uint64_t lua_target = 0xe7e430;
/* True when the three loadbuffer calls sit where update 01.03's code has them. Also the game check:
 * the same structure in the player's own eboot.bin, no reference data from the game. */
static int lua_calls_match(Segment *segments, uint64_t count) {
    for (unsigned i = 0; i < 3; ++i) {
        int32_t relative;
        if (!mapped(segments, count, lua_calls[i], 5) || image[lua_calls[i]] != 0xe8) return 0;
        memcpy(&relative, image + lua_calls[i] + 1, 4);
        if (lua_calls[i] + 5 + (int64_t)relative != lua_target) return 0;
    }
    return 1;
}

/* The port is made for the game code of update 01.03 (docs/game-files.md): the frame rate patches
 * and every hook below look for it at fixed places. Other game code (the base game, another update)
 * started anyway but ran without them: 30 FPS, none of the fixes, stock GPU memory (report
 * 2026-12-17, started from RecompLauncher). So the game stops here with a message box in the
 * player's language. TLG_ALLOW_OTHER_EBOOT=1 starts it anyway (developers). */
extern void tlg_wrong_game_code(void);
static void require_game_code(Segment *segments, uint64_t count) {
    if (lua_calls_match(segments, count)) return;
    const char *allow = getenv("TLG_ALLOW_OTHER_EBOOT");
    if (allow && !strcmp(allow, "1")) {
        printf("Game code: not update 01.03; started anyway (TLG_ALLOW_OTHER_EBOOT=1)\n");
        return;
    }
    printf("Game code: eboot.bin is not update 01.03; the game does not start (install update 01.03)\n");
    fflush(NULL);
    tlg_wrong_game_code();
    _exit(3);
}

static void install_lua_hook(Segment *segments, uint64_t count) {
    static const uint64_t *calls = lua_calls;
    const uint64_t target = lua_target;
    if (!lua_calls_match(segments, count)) goto mismatch;
    unsigned char *stub = allocate(page_size);
    static const unsigned char jump[] = {0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0}; /* movabs rax; jmp rax */
    memcpy(stub, jump, sizeof(jump));
    const uintptr_t helper = (uintptr_t)tlg_lua_load;
    memcpy(stub + 2, &helper, 8);
    int32_t displacements[3];
    for (unsigned i = 0; i < 3; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + calls[i] + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Lua hook: unavailable (outside relative-call range)\n");
            return;
        }
        displacements[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    tlg_lua_status((uintptr_t)(image + target));
    for (unsigned i = 0; i < 3; ++i) memcpy(image + calls[i] + 1, &displacements[i], 4);
    printf("Lua hook: ready (3 loadbuffer calls)\n");
    return;
mismatch:
    printf("Lua hook: unavailable (code signature mismatch)\n");
}

/* Host helpers for the guest patches below (both platforms). */
static uint32_t host_thread_id(void) {
#ifdef _WIN32
    return (uint32_t)GetCurrentThreadId();
#else
    return (uint32_t)syscall(SYS_gettid);
#endif
}
static uint64_t host_ticks_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}
static void host_sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    if (ms) usleep(ms * 1000);
    else sched_yield();
#endif
}

/* Button and stick hold counts at any frame rate (input_timing.h); TLG_INPUT_TIMING=0 is off. */
static void install_input_timing(Segment *segments, uint64_t count) {
    const char *enabled = getenv("TLG_INPUT_TIMING");
    if (enabled && !strcmp(enabled, "0")) return;
    for (size_t i = 0; i < sizeof(tlg_input_code) / sizeof(tlg_input_code[0]); ++i) {
        const TlgInputCode *code = &tlg_input_code[i];
        if (!mapped(segments, count, code->address, code->size) ||
            tlg_input_fnv(image + code->address, code->size) != code->fnv) {
            printf("Input timing: unavailable (code signature mismatch at 0x%x)\n", code->address);
            return;
        }
    }
    unsigned char *stubs = allocate(page_size);
    unsigned char entry[TLG_INPUT_ENTRY_SIZE], copy[TLG_INPUT_COPY_SIZE];
    if (!tlg_input_rel_branch(entry, (uintptr_t)(image + TLG_INPUT_UPDATE),
            (uintptr_t)(stubs + TLG_INPUT_ENTRY_RELAY), sizeof(entry), 0) ||
        !tlg_input_rel_branch(copy, (uintptr_t)(image + TLG_INPUT_COPY),
            (uintptr_t)(stubs + TLG_INPUT_COPY_RELAY), sizeof(copy), 1)) {
        printf("Input timing: unavailable (outside relative-jump range)\n");
        return;
    }
    tlg_input_build_stubs(stubs, image + TLG_INPUT_UPDATE,
                          (uintptr_t)tlg_input_update, (uintptr_t)tlg_input_copy);
    protect(stubs, page_size, 5);
    tlg_input_configure((TlgInputUpdate)(stubs + TLG_INPUT_TRAMPOLINE));
    memcpy(image + TLG_INPUT_UPDATE, entry, sizeof(entry));
    memcpy(image + TLG_INPUT_COPY, copy, sizeof(copy));
    printf("Input timing: ready (button and stick hold counts at the 30 FPS pace)\n");
}

/* Bind guard (the load crash family, 2026-10-28; TLG_BIND_GUARD: 1 fix, the default; 2 log only;
 * 0 off). A job ({ptr, flags} entries at +0x88, count +0x90) binds what its entries borrow into
 * its effect (+0x38, vt 0x16f0150): entry flag bit 28 marks an entry changed, job flag bit 30
 * (+0x40) asks the render thread's consume (0xee5130) for a refresh, which re-borrows the marked
 * entries, clears each mark (0xee83d8) and then bit 30 (0xee83f3), both plain read-modify-writes.
 * The main thread's job update (0xe5f310) sets bit 30 first (0xe5f514), then re-inits wrappers
 * (0xe44a80, their node goes to a deferred delete) and marks their entries (0xe60d0b, 0xe60ecb).
 * A consume between the two refreshes too early and clears bit 30: the later mark stays with no
 * refresh asked, and the effect keeps the dropped node after it is freed. The Dispatch then binds
 * freed memory (path A, 0x1479c24), or CopyResource gets the stale node's resource (+0x2b0, path B:
 * "CopyResource Error ... ByteWidth is not same"). Before each consume this asks the refresh again
 * for a job with a mark and no bit 30 (check A). An effect that binds a node or wrapper none of its
 * entries resolves to while nothing is marked (check C: the mark itself was lost to the plain
 * writes) gets its borrowing entries marked first. The refresh only overwrites the effect's slots
 * and borrows each wrapper's current node (making one into the wrapper when missing), so an extra
 * refresh changes nothing; owned pairs (flag 0x100, new nodes on every mark) are never marked. */
typedef void (ABI *BindConsume)(void *context, void *packet);
static BindConsume bind_consume_next;
static unsigned bind_mode;
/* check A hits, check C hits, jobs checked, effects compared in full; detail lines */
static int64_t bind_counts[4], bind_shown[2], bind_lines;

static int bind_heap(uint64_t v, uint64_t n) { return v >= UINT64_C(0x1000000000) && v + n <= UINT64_C(0x1069800000) && !(v & 7); }
static uint64_t bind_q(uint64_t v) { return *(uint64_t *)(uintptr_t)v; }
static uint32_t bind_d(uint64_t v) { return *(uint32_t *)(uintptr_t)v; }
/* The wrapper an entry borrows from (the refresh's resolution by flags & 0xf00000); 0 for none,
 * 1 when a step is unreadable. */
static uint64_t bind_wrapper(uint64_t p, uint32_t flags) {
    if (!p) return 0;
    switch (flags & 0xf00000) {
    case 0x200000: {
        if (!bind_heap(p, 0x90)) return 1;
        const uint64_t q = bind_q(bind_q(p + 0x88) ? p + 0x88 : p + 0x80);
        if (!q) return 0;
        if (!bind_heap(q, 0x50)) return 1;
        p = bind_q(q + 0x48);
        break;
    }
    case 0x100000:
        if (!bind_heap(p, 0x50)) return 1;
        p = bind_q(p + 0x48);
        break;
    }
    return !p || bind_heap(p, 0x40) ? p : 1;
}
static int bind_in(const uint64_t *set, unsigned n, uint64_t v) {
    for (unsigned i = 0; i < n; ++i)
        if (set[i] == v) return 1;
    return 0;
}
static void bind_note(const char *what, uint64_t job, uint64_t table, int entry, unsigned slot, int index, uint64_t value) {
    if (__atomic_fetch_add(&bind_lines, 1, __ATOMIC_RELAXED) >= 50) return;
    const uint64_t p = entry >= 0 ? bind_q(table + 16 * entry) : 0;
    const uint32_t f = entry >= 0 ? bind_d(table + 16 * entry + 8) : 0;
    const uint64_t w = entry >= 0 ? bind_wrapper(p, f) : 0;
    printf("Bind guard: %s (%s): job %#" PRIx64 " vt +%#" PRIx64 " flags %#x dirty %#x", what,
           bind_mode == 1 ? "refresh asked" : "log only", job, bind_q(job) - (uint64_t)(uintptr_t)image,
           bind_d(job + 0x40), bind_heap(job, 0x460) ? *(unsigned char *)(uintptr_t)(job + 0x45c) : 0xffu);
    if (entry >= 0)
        printf(", entry %d flags %#x ptr %#" PRIx64 " wrapper %#" PRIx64 " node %#" PRIx64, entry, f, p, w,
               w > 1 ? bind_q(w + 0x38) : 0);
    if (slot && index >= 0) printf(", effect +%#x[%d] holds %#" PRIx64, slot, index, value);
    else if (slot) printf(", effect +%#x holds %#" PRIx64, slot, value);
    printf("\n");
}
/* Check C for one job: the effect slot that binds something none of the entries resolves to
 * (0 when every slot is current or the job cannot be read in full); *index gets the array element
 * (-1 for a field) and *value what it holds. */
static unsigned bind_stale(uint64_t eff, uint64_t table, uint32_t count, int *index, uint64_t *value) {
    uint64_t wrappers[64], nodes[64 + 128], sources[64 + 128];
    unsigned nw = 0, nn = 0, ns = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t w = bind_wrapper(bind_q(table + 16 * i), bind_d(table + 16 * i + 8));
        if (w == 1) return 0;
        if (!w) continue;
        wrappers[nw++] = w;
        if (bind_q(w + 0x38)) nodes[nn++] = bind_q(w + 0x38);
    }
    const uint64_t owned = bind_q(eff + 0xf8);
    const uint32_t owned_count = bind_d(eff + 0x100);
    if (owned_count > 128 || (owned_count && !bind_heap(owned, 8 * owned_count))) return 0;
    for (uint32_t i = 0; i < owned_count; ++i)
        if (bind_q(owned + 8 * i)) nodes[nn++] = bind_q(owned + 8 * i);
    for (unsigned i = 0; i < nn; ++i)
        if (bind_heap(nodes[i], 0x28)) sources[ns++] = bind_q(nodes[i] + 0x20);
    /* {ptr, u32 count, u32 cap}: nodes at +0x48 +0x80 +0xb8 +0xd8, wrappers at +0x30 +0x68 +0xa0 */
    static const unsigned arrays[7] = {0x48, 0x80, 0xb8, 0xd8, 0x30, 0x68, 0xa0};
    for (unsigned a = 0; a < 7; ++a) {
        const uint64_t arr = bind_q(eff + arrays[a]);
        const uint32_t n = bind_d(eff + arrays[a] + 8);
        if (n > 256 || (n && !bind_heap(arr, 8 * n))) return 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t v = bind_q(arr + 8 * i);
            if (v && !(a < 4 ? bind_in(nodes, nn, v) : bind_in(wrappers, nw, v))) {
                *index = (int)i;
                *value = v;
                return arrays[a];
            }
        }
    }
    static const unsigned fields[4] = {0x2c0, 0x2c8, 0x2b0, 0x2b8};   /* wrappers, then node sources */
    for (unsigned a = 0; a < 4; ++a) {
        const uint64_t v = bind_q(eff + fields[a]);
        if (v && !(a < 2 ? bind_in(wrappers, nw, v) : bind_in(sources, ns, v))) {
            *index = -1;
            *value = v;
            return fields[a];
        }
    }
    __atomic_fetch_add(&bind_counts[3], 1, __ATOMIC_RELAXED);
    return 0;
}
static void bind_guard_check(void *packet) {
    const unsigned char *link = *(unsigned char **)((unsigned char *)packet + 0x29e10);
    for (unsigned n = 0; link && n < 65536; ++n, link = *(unsigned char **)link) {
        const uint64_t job = *(uint64_t *)(link + 8);
        if (!bind_heap(job, 0x98)) continue;
        uint32_t *flags = (uint32_t *)(uintptr_t)(job + 0x40);
        const uint64_t eff = bind_q(job + 0x38), table = bind_q(job + 0x88);
        const uint32_t count = bind_d(job + 0x90);
        if (!eff || (__atomic_load_n(flags, __ATOMIC_RELAXED) & 0xc0000000) || !count || count > 64 ||
            !bind_heap(table, 16 * count))
            continue;
        __atomic_fetch_add(&bind_counts[2], 1, __ATOMIC_RELAXED);
        int marked = -1;
        for (uint32_t i = 0; i < count && marked < 0; ++i)
            if (bind_d(table + 16 * i + 8) & 0x10000000) marked = (int)i;
        if (marked >= 0) {   /* check A */
            bind_note("entry marked, no refresh asked", job, table, marked, 0, -1, 0);
            if (bind_mode == 1) __atomic_fetch_or(flags, 0x40000000, __ATOMIC_RELAXED);
            __atomic_fetch_add(&bind_counts[0], 1, __ATOMIC_RELAXED);
            continue;
        }
        uint64_t value = 0;
        int index = -1;
        const unsigned slot = bind_heap(eff, 0x2d8) && bind_q(eff) == (uint64_t)(uintptr_t)(image + 0x16f0150)
                              ? bind_stale(eff, table, count, &index, &value) : 0;
        if (!slot) continue;
        bind_note("effect binds a stale object, no entry marked", job, table, -1, slot, index, value);
        __atomic_fetch_add(&bind_counts[1], 1, __ATOMIC_RELAXED);
        if (bind_mode != 1) continue;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t *f = (uint32_t *)(uintptr_t)(table + 16 * i + 8);
            const uint32_t now = *f;
            if (!(now & 0x100) && (now & 0xfe00) && bind_wrapper(bind_q(table + 16 * i), now) > 1)
                __atomic_fetch_or(f, 0x10000000, __ATOMIC_RELAXED);
        }
        __atomic_fetch_or(flags, 0x40000000, __ATOMIC_RELAXED);
    }
}
static ABI void bind_guard_consume(void *context, void *packet) {
    bind_guard_check(packet);
    bind_consume_next(context, packet);
    static uint64_t last;
    const uint64_t now = host_ticks_ms();
    if (now - last < 10000) return;
    last = now;
    const int64_t a = __atomic_load_n(&bind_counts[0], __ATOMIC_RELAXED), c = __atomic_load_n(&bind_counts[1], __ATOMIC_RELAXED);
    if (bind_mode == 1 && a == bind_shown[0] && c == bind_shown[1]) return;   /* log only: every 10 s */
    bind_shown[0] = a;
    bind_shown[1] = c;
    printf("Bind guard: so far %" PRId64 " marked entries with no refresh asked, %" PRId64
           " stale bindings with no entry marked (%s); %" PRId64 " jobs checked, %" PRId64 " effects compared\n", a, c,
           bind_mode == 1 ? "refresh asked each time" : "log only", __atomic_load_n(&bind_counts[2], __ATOMIC_RELAXED),
           __atomic_load_n(&bind_counts[3], __ATOMIC_RELAXED));
}
static void install_bind_guard(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_BIND_GUARD");
    bind_mode = mode ? (unsigned)strtoul(mode, NULL, 0) : 1;
    if (!bind_mode) return;
    /* the consume's refresh test and its bit 30 clear */
    static const unsigned char test[9] = {0x41,0x8b,0x46,0x40, 0xa9,0x00,0x00,0x00,0x40};
    static const unsigned char clear[13] = {0x41,0x8b,0x46,0x40, 0x25,0xff,0xff,0xff,0xbf, 0x41,0x89,0x46,0x40};
    const uint64_t call = 0xc577f4, consume = 0xee5130;
    int32_t relative;
    if (!mapped(segments, count, 0xee7814, sizeof(test)) || memcmp(image + 0xee7814, test, sizeof(test)) ||
        !mapped(segments, count, 0xee83f3, sizeof(clear)) || memcmp(image + 0xee83f3, clear, sizeof(clear)) ||
        !mapped(segments, count, call, 5) || image[call] != 0xe8)
        goto mismatch;
    memcpy(&relative, image + call + 1, 4);
    const uint64_t target = call + 5 + (int64_t)relative;   /* the consume, or another hook's stub */
    if (target != consume && mapped(segments, count, target, 1)) goto mismatch;
    unsigned char *stub = allocate(page_size);
    static const unsigned char jump[] = {0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0}; /* movabs rax; jmp rax */
    const uintptr_t hook = (uintptr_t)bind_guard_consume;
    memcpy(stub, jump, sizeof(jump));
    memcpy(stub + 2, &hook, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + call + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Bind guard: unavailable (outside relative-call range)\n");
        return;
    }
    bind_consume_next = (BindConsume)((uintptr_t)image + target);
    protect(stub, page_size, 5);
    relative = (int32_t)delta;
    memcpy(image + call + 1, &relative, 4);
    printf("Bind guard: ready (%s)\n", bind_mode == 1 ? "fix" : "log only");
    return;
mismatch:
    printf("Bind guard: unavailable (code signature mismatch)\n");
}

/* Async result guard (#86; upstream HayatoG/tlg_pc #95 #103 #121 #131; TLG_ASYNC_GUARD: 1 fix,
 * the default; 0 off). The game's async-compute result reader (0xc4c570) walks result records
 * and takes each record's object from a pool table by an index stored in the record (bits 16+).
 * It checks the entry inside the pool (bounds, null, 0xdeadc0de) but not the pool itself: when
 * the results name a pool that is gone by the time they arrive (seen 10-15 s after a cutscene
 * ended), the table holds null and the spinlock take at 0x271980 / 0x2819c0 writes to
 * null + 0x24 / 0x44 (faults at 0x2719aa and 0x2819ea). The two lookups seen crashing get the
 * missing null test: such a record is skipped, as the game does for a stale entry.
 * TLG_ASYNC_GUARD=2 (test only) skips every record, to exercise the skip path.
 * #93: a scan of every pool-table lookup that feeds these two spinlocks found three more without
 * the null test: 0xc4d8a9 (same reader, fault at 0x2819ea from 0xc4d8c0) and 0xc4a3b5 / 0xc4afc5
 * in the twin reader 0xc49540. They are guarded the same way (see install_async_guard_more).
 * Root cause (results arriving long after their pool is freed) is tracked in #94. */
static const char *const async_guard_sites[6] = {"0xc4cdc4", "0xc4d62f", "0xc4d8a9", "0xc4a3b5", "0xc4afc5", "0xc4c6a4"};
static int64_t async_guard_skips[6];
/* async guard detail (log only, no behaviour change): what a skip note shows, to tell a pool freed a few frames
 * before (area unload, reload, mission change) from compute results that arrive late. Every stub
 * pushes the game's registers in this order before it calls the note; rsp is the game's rsp at
 * the site. Where each site keeps its record (read from the game code at the five sites):
 *   0 0xc4cdc4: table rcx, index rax, pool list [rbp-0x520], record r12+r14 (0x90 bytes, index at +0x80)
 *   1 0xc4d62f: table rax, index rcx, pool list rdx, record rbx + 40 * ([rbp-0x550])[r13] (index at +0x24)
 *   2 0xc4d8a9: table rdx, index rax, pool list [rbp-0x4f8], record r12 (0x30 bytes, index at +0x28)
 *   3 0xc4a3b5: table rdx, index [rsp+0xa0], pool list [rsp+0xc0]; a walk over every pool, no record
 *   4 0xc4afc5: table rcx, index rax, pool list [rsp+0x98]; a walk over every pool, no record
 *   5 0xc4c6a4: table rcx, index rax, pool list rdx+0x31e30 (the list itself), record r14+rbx (0x70 bytes, index at +0x6a)
 * A pool list is {table, 32-bit count}. Every read goes through async_guard_peek, which cannot fault:
 * a wrong guess here costs a line that says "unreadable", never the game. */
struct async_guard_regs { uint64_t rax, rcx, rdx, rbx, rbp, r12, r13, r14; };
static int async_guard_detail = 1;   /* TLG_ASYNC_GUARD_DETAIL=0: only the "skipped" line, as before */
void tlg_compute_state(char *out, size_t size);   /* liverpool.cpp: slowest compute times, open work */
int64_t tlg_compute_wait_submitted(int64_t timeout_us); /* liverpool.cpp TEST: waited us, or -1-waited on timeout */
static size_t async_guard_peek(void *to, uint64_t from, size_t size) {
#ifdef _WIN32
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)from, to, size, &got) ? (size_t)got : 0;
#else
    struct iovec lo = {to, size}, ro = {(void *)(uintptr_t)from, size};
    const ssize_t got = process_vm_readv(getpid(), &lo, 1, &ro, 1, 0);
    return got > 0 ? (size_t)got : 0;
#endif
}
static uint64_t async_guard_u64(uint64_t from, int *ok) {
    uint64_t v = 0;
    if (async_guard_peek(&v, from, 8) != 8) *ok = 0;
    return v;
}
static void async_guard_context(uint64_t site, const struct async_guard_regs *r, uint64_t rsp) {
    static char text[3072];
    static int busy;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return;   /* rare; a second one at once is left out */
    int ok = 1;
    uint64_t table = 0, index = 0, list = 0, record = 0, size = 0, field = 0;
    switch (site) {
    case 0: table = r->rcx; index = r->rax; list = async_guard_u64(r->rbp - 0x520, &ok);
            record = r->r12 + r->r14; size = 0x90; field = 0x80; break;
    case 1: {
            table = r->rax; index = r->rcx; list = r->rdx;
            uint32_t slot = 0;
            const uint64_t order = async_guard_u64(r->rbp - 0x550, &ok);
            if (ok && async_guard_peek(&slot, order + 4 * (uint64_t)(int64_t)(int32_t)r->r13, 4) == 4) {
                record = r->rbx + 40 * (uint64_t)slot; size = 0x28; field = 0x24;
            }
            break;
        }
    case 2: table = r->rdx; index = r->rax; list = async_guard_u64(r->rbp - 0x4f8, &ok);
            record = r->r12; size = 0x30; field = 0x28; break;
    case 3: { uint32_t i = 0; table = r->rdx; ok = async_guard_peek(&i, rsp + 0xa0, 4) == 4; index = i;
              list = async_guard_u64(rsp + 0xc0, &ok); break; }
    case 5: table = r->rcx; index = r->rax; list = r->rdx + 0x31e30;
            record = r->r14 + r->rbx; size = 0x70; field = 0x68; break;
    default: table = r->rcx; index = r->rax; list = async_guard_u64(rsp + 0x98, &ok); break;
    }
    int n = snprintf(text, sizeof(text), "Async guard: skip detail: site %s, pool index %" PRIu64 ", table 0x%" PRIx64,
                     async_guard_sites[site], index, table);
    /* the pool list: its table must be the one the game indexed, else the count is not this table's */
    uint32_t count = 0;
    const int have_list = ok && list && async_guard_u64(list, &ok) == table && ok &&
                          async_guard_peek(&count, list + 8, 4) == 4;
    if (have_list) {
        n += snprintf(text + n, sizeof(text) - n, ", %u pools in the list", count);
        static uint64_t entries[512];   /* under busy; kept off the game thread's stack */
        const uint32_t seen = count < 512 ? count : 512;
        if (seen && async_guard_peek(entries, table, 8 * (size_t)seen) == 8 * (size_t)seen) {
            unsigned empty = 0;
            for (uint32_t i = 0; i < seen; ++i) empty += !entries[i];
            n += snprintf(text + n, sizeof(text) - n, ", %u empty%s; neighbours", empty, seen < count ? " (first 512)" : "");
            for (int64_t i = (int64_t)index - 3; i <= (int64_t)index + 3; ++i)
                if (i >= 0 && i < (int64_t)seen && n > 0 && (size_t)n < sizeof(text))
                    n += snprintf(text + n, sizeof(text) - n, " %" PRId64 ":%s", i, entries[i] ? "set" : "empty");
        } else if (n > 0 && (size_t)n < sizeof(text)) {
            n += snprintf(text + n, sizeof(text) - n, ", table unreadable");
        }
        if (index >= count && n > 0 && (size_t)n < sizeof(text))
            n += snprintf(text + n, sizeof(text) - n, "; index past the end of the list");
    } else if (n > 0 && (size_t)n < sizeof(text)) {
        n += snprintf(text + n, sizeof(text) - n, ", pool list unreadable or not this table (0x%" PRIx64 ")", list);
    }
    if (n > 0 && (size_t)n < sizeof(text)) {
        if (!size) {
            n += snprintf(text + n, sizeof(text) - n, "; %s\n", site >= 3 ? "a walk over every pool, no record" : "record unreadable");
        } else {
            unsigned char bytes[0x90];
            const size_t got = async_guard_peek(bytes, record, size);
            uint32_t named = 0;
            if (got >= field + 4) memcpy(&named, bytes + field, 4);
            n += snprintf(text + n, sizeof(text) - n, "; record 0x%" PRIx64 " (%zu bytes, names pool %u slot %u):",
                          record, (size_t)size, named >> 16, named & 0xffff);
            for (size_t i = 0; i < got && n > 0 && (size_t)n + 4 < sizeof(text); ++i)
                n += snprintf(text + n, sizeof(text) - n, "%s%02x", i % 4 ? "" : " ", bytes[i]);
            if (got < size && n > 0 && (size_t)n < sizeof(text)) n += snprintf(text + n, sizeof(text) - n, " (unreadable after %zu)", got);
            if (n > 0 && (size_t)n < sizeof(text)) n += snprintf(text + n, sizeof(text) - n, "\n");
        }
    }
    fputs(text, stdout);
    tlg_compute_state(text, sizeof(text));
    printf("Async guard: compute at the skip: %s\n", text);
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}
static ABI void async_guard_note(uint64_t site, const struct async_guard_regs *regs, uint64_t rsp) {
    if (site >= 6) return;
    const int64_t n = __atomic_add_fetch(&async_guard_skips[site], 1, __ATOMIC_RELAXED);
    if (n <= 5 || !(n & (n - 1))) {
        /* t = same steady clock as the GPU "Compute timing" lines (QPC on Windows). */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        printf("Async guard: skipped a result for a missing pool (site %s, %" PRId64
               " so far, t=%.3f s)\n",
               async_guard_sites[site], n, ts.tv_sec + ts.tv_nsec / 1e9);
        if (async_guard_detail) async_guard_context(site, regs, rsp);
    }
}
static unsigned char *async_guard_abs(unsigned char *p, unsigned char reg_op, uint64_t value, unsigned char modrm) {
    *p++ = 0x48; *p++ = reg_op; memcpy(p, &value, 8); p += 8;   /* movabs rax|rdi, value */
    if (modrm) { *p++ = 0xff; *p++ = modrm; }                    /* call rax (d0) | jmp rax (e0) */
    return p;
}
static void install_async_guard(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_ASYNC_GUARD");
    const unsigned long guard_mode = mode ? strtoul(mode, NULL, 0) : 1;
    if (!guard_mode) return;
    const char *detail = getenv("TLG_ASYNC_GUARD_DETAIL");
    async_guard_detail = !detail || strtoul(detail, NULL, 0) != 0;
    /* site 0: mov r13,[rcx+8*rax]; lea rdi,[r13+0x10]; call 0x271980 -> back at 0xc4cdd1, skip to 0xc4d30a
     * site 1: mov r12,[rax+8*rcx]; lea r14,[r12+0x30]; mov rdi,r14; call 0x2819c0 -> back at 0xc4d640,
     *         skip: xor ecx,ecx; inc r13d; to 0xc4d6ff */
    static const unsigned char expect0[13] = {0x4c,0x8b,0x2c,0xc1, 0x49,0x8d,0x7d,0x10, 0xe8,0xaf,0x4b,0x62,0xff};
    static const unsigned char expect1[17] = {0x4c,0x8b,0x24,0xc8, 0x4d,0x8d,0x74,0x24,0x30, 0x4c,0x89,0xf7, 0xe8,0x80,0x43,0x63,0xff};
    static const unsigned char head0[] = {0x4c,0x8b,0x2c,0xc1, 0x4d,0x85,0xed, 0x74,0x1c, 0x49,0x8d,0x7d,0x10};
    static const unsigned char head1[] = {0x4c,0x8b,0x24,0xc8, 0x4d,0x85,0xe4, 0x74,0x20, 0x4d,0x8d,0x74,0x24,0x30, 0x4c,0x89,0xf7};
    static const unsigned char skip1[] = {0x31,0xc9, 0x41,0xff,0xc5};
    /* async guard detail: push r14,r13,r12,rbp,rbx,rdx,rcx,rax (struct async_guard_regs, 64 bytes: rsp stays 16-aligned
     * as at the game's own call there); mov rsi,rsp; lea rdx,[rsp+0x40] (the game's rsp). After: add rsp,0x40 */
    static const unsigned char regs01[] = {0x41,0x56, 0x41,0x55, 0x41,0x54, 0x55, 0x53, 0x52, 0x51, 0x50,
                                           0x48,0x89,0xe6, 0x48,0x8d,0x54,0x24,0x40};
    static const unsigned char regs_drop[] = {0x48,0x83,0xc4,0x40};
    const uint64_t at[2] = {0xc4cdc4, 0xc4d62f}, back[2] = {0xc4cdd1, 0xc4d640}, skip[2] = {0xc4d30a, 0xc4d6ff};
    const uint64_t lock[2] = {0x271980, 0x2819c0};
    if (!mapped(segments, count, at[0], sizeof(expect0)) || memcmp(image + at[0], expect0, sizeof(expect0)) ||
        !mapped(segments, count, at[1], sizeof(expect1)) || memcmp(image + at[1], expect1, sizeof(expect1))) {
        printf("Async guard: unavailable (code signature mismatch)\n");
        return;
    }
    unsigned char *stub = allocate(page_size), *p = stub, *entry[2];
    for (unsigned i = 0; i < 2; ++i) {
        entry[i] = p;
        if (i == 0) { memcpy(p, head0, sizeof(head0)); p += sizeof(head0); }
        else { memcpy(p, head1, sizeof(head1)); p += sizeof(head1); }
        if (guard_mode == 2) entry[i][7] = 0xeb;   /* jz -> jmp: skip all */
        unsigned char *taken = p;
        p = async_guard_abs(p, 0xb8, (uintptr_t)image + lock[i], 0xd0);
        p = async_guard_abs(p, 0xb8, (uintptr_t)image + back[i], 0xe0);
        if ((size_t)(p - taken) != (i == 0 ? 0x1c - 4u : 0x20 - 8u)) fail("async guard: stub layout");
        memcpy(p, regs01, sizeof(regs01)); p += sizeof(regs01);          /* async guard detail: registers, rsi, rdx */
        p = async_guard_abs(p, 0xbf, i, 0);                                /* rdi = site */
        p = async_guard_abs(p, 0xb8, (uintptr_t)async_guard_note, 0xd0);
        memcpy(p, regs_drop, sizeof(regs_drop)); p += sizeof(regs_drop);
        if (i == 1) { memcpy(p, skip1, sizeof(skip1)); p += sizeof(skip1); }
        p = async_guard_abs(p, 0xb8, (uintptr_t)image + skip[i], 0xe0);
    }
    int32_t relative[2];
    for (unsigned i = 0; i < 2; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)entry[i] - (int64_t)(uintptr_t)(image + at[i] + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Async guard: unavailable (outside relative-jump range)\n");
            return;
        }
        relative[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    for (unsigned i = 0; i < 2; ++i) {
        const size_t length = i == 0 ? sizeof(expect0) : sizeof(expect1);
        image[at[i]] = 0xe9;
        memcpy(image + at[i] + 1, &relative[i], 4);
        memset(image + at[i] + 5, 0x90, length - 5);
    }
    printf("Async guard: ready (2 pool lookups%s)\n", guard_mode == 2 ? ", TEST: skipping every record" : "");
}

/* #93: three more pool lookups, each copied into a stub as: the original load, test reg,reg,
 * jz skip, the rest of the displaced bytes, jmp back. The skip path lands where the game itself
 * skips the record (a stale or empty entry), so nothing is locked or half-done. Unlike the first
 * two sites, a register the game still needs can be live there (eax = loop count at 0xc4aa50),
 * so the skip path keeps every register: integer ones pushed, vector state via xsave, flags dead. */
static unsigned char *async_guard_emit(unsigned char *p, const void *bytes, size_t n) {
    memcpy(p, bytes, n);
    return p + n;
}
static unsigned char *async_guard_jmp_abs(unsigned char *p, uint64_t target) {   /* jmp [rip+0]; .quad */
    static const unsigned char op[] = {0xff, 0x25, 0, 0, 0, 0};
    p = async_guard_emit(p, op, sizeof(op));
    memcpy(p, &target, 8);
    return p + 8;
}
static void install_async_guard_more(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_ASYNC_GUARD");
    const unsigned long guard_mode = mode ? strtoul(mode, NULL, 0) : 1;
    if (!guard_mode) return;
    unsigned regs[4];
    if (!__get_cpuid(1, &regs[0], &regs[1], &regs[2], &regs[3]) || !(regs[2] & (1u << 27))) {
        printf("Async guard: extra lookups unavailable (no OS xsave)\n");
        return;
    }
    __cpuid_count(0xd, 0, regs[0], regs[1], regs[2], regs[3]);
    if (regs[1] == 0 || regs[1] > 0xc00) {   /* ebx: xsave size for the enabled state */
        printf("Async guard: extra lookups unavailable (xsave area %u bytes)\n", regs[1]);
        return;
    }
    static const struct {
        uint64_t at, back, skip;
        unsigned char reg_test[3];   /* test reg,reg on the loaded register */
        unsigned char length;        /* displaced bytes: the load first (4 bytes), then the rest */
        unsigned char expect[11];
    } site[3] = {
        /* mov r13,[rdx+rax*8]; mov [rbp-0x500],rcx -> skip to 0xc4d9e5 (reload r13, next record) */
        {0xc4d8a9, 0xc4d8b4, 0xc4d9e5, {0x4d,0x85,0xed}, 11, {0x4c,0x8b,0x2c,0xc2, 0x48,0x89,0x8d,0x00,0xfb,0xff,0xff}},
        /* mov rcx,[rdx+rcx*8]; cmp dword [rcx+0x18],0 -> skip to 0xc4aa50 (the game's own skip) */
        {0xc4a3b5, 0xc4a3bd, 0xc4aa50, {0x48,0x85,0xc9}, 8, {0x48,0x8b,0x0c,0xca, 0x83,0x79,0x18,0x00}},
        /* mov r12,[rcx+rax*8]; lea r14,[r12+0x30] -> skip to 0xc4b0e0 (the game's own skip) */
        {0xc4afc5, 0xc4afce, 0xc4b0e0, {0x4d,0x85,0xe4}, 9, {0x4c,0x8b,0x24,0xc1, 0x4d,0x8d,0x74,0x24,0x30}},
    };
    for (unsigned i = 0; i < 3; ++i)
        if (!mapped(segments, count, site[i].at, site[i].length) ||
            memcmp(image + site[i].at, site[i].expect, site[i].length) ||
            !mapped(segments, count, site[i].skip, 1)) {
            printf("Async guard: extra lookups unavailable (code signature mismatch at 0x%" PRIx64 ")\n", site[i].at);
            return;
        }
    /* site 5 (0xc4c6a4, phase 1 of the reader 0xc4c570, the lookup the scan of #93 missed because its
     * lock is a third copy of the spinlock, 0x583580, for the pool list at ctx+0x31e30: the other
     * lookups use 0x271980 and 0x2819c0). It crashed at 0x5835aa (null + 0x24, minidump 2026-12-16):
     *   mov r12,[rcx+rax*8]; lea rdi,[r12+0x10]; call 0x583580 -> back at the call (0xc4c6ad)
     * Here the index is also tested against the list's count ([rdx+0x31e38]): every skip logged
     * so far named a pool at or past the end of the list, so table[index] was read out of bounds.
     * The skip path marks the record as not processed ([rbp+r15-0x440] = 0, which phase 2 checks)
     * and takes the loop's own tail (r14 = count, r15++, cmp r15,r14 at 0xc4c7f9): it must not land
     * on 0xc4c7c9, which unlocks [r12+0x24] and so faults again with r12 = 0. */
    static const unsigned char expect5[14] = {0x4c,0x8b,0x24,0xc1, 0x49,0x8d,0x7c,0x24,0x10,
                                              0xe8,0xce,0x6e,0x93,0xff};
    const uint64_t at5 = 0xc4c6a4, back5 = 0xc4c6ad, skip5 = 0xc4c7f9;
    if (!mapped(segments, count, at5, sizeof(expect5)) || memcmp(image + at5, expect5, sizeof(expect5)) ||
        !mapped(segments, count, skip5, 1)) {
        printf("Async guard: extra lookups unavailable (code signature mismatch at 0x%" PRIx64 ")\n", at5);
        return;
    }
    /* skip path: push rbp; mov rbp,rsp; push rax,rcx,rdx,rsi,rdi,r8-r11; and rsp,-64; sub rsp,0xc00;
     * zero the xsave header; eax=edx=-1; xsave64 [rsp]; rdi=site; rax=note; call rax; eax=edx=-1; xrstor64 [rsp];
     * lea rsp,[rbp-72]; pop r11-r8,rdi,rsi,rdx,rcx,rax; pop rbp; jmp skip */
    static const unsigned char save[] = {
        0x55, 0x48,0x89,0xe5, 0x50, 0x51, 0x52, 0x56, 0x57, 0x41,0x50, 0x41,0x51, 0x41,0x52, 0x41,0x53,
        0x48,0x83,0xe4,0xc0, 0x48,0x81,0xec,0x00,0x0c,0x00,0x00,
        /* xor eax,eax; mov [rsp+0x200+8k],rax (k 0..7): the xsave header must start zeroed */
        0x31,0xc0,
        0x48,0x89,0x84,0x24,0x00,0x02,0,0, 0x48,0x89,0x84,0x24,0x08,0x02,0,0,
        0x48,0x89,0x84,0x24,0x10,0x02,0,0, 0x48,0x89,0x84,0x24,0x18,0x02,0,0,
        0x48,0x89,0x84,0x24,0x20,0x02,0,0, 0x48,0x89,0x84,0x24,0x28,0x02,0,0,
        0x48,0x89,0x84,0x24,0x30,0x02,0,0, 0x48,0x89,0x84,0x24,0x38,0x02,0,0,
        0xb8,0xff,0xff,0xff,0xff, 0xba,0xff,0xff,0xff,0xff, 0x48,0x0f,0xae,0x24,0x24};
    static const unsigned char restore[] = {
        0xb8,0xff,0xff,0xff,0xff, 0xba,0xff,0xff,0xff,0xff, 0x48,0x0f,0xae,0x2c,0x24,
        0x48,0x8d,0x65,0xb8, 0x41,0x5b, 0x41,0x5a, 0x41,0x59, 0x41,0x58, 0x5f, 0x5e, 0x5a, 0x59, 0x58, 0x5d};
    /* async guard detail: the same register block as at the first two sites, from the saved copies where the save
     * path changed them: push r14,r13,r12, [rbp] (the game's rbp), rbx, [rbp-24] (rdx), [rbp-16] (rcx),
     * [rbp-8] (rax); mov rsi,rsp; lea rdx,[rbp+8] (the game's rsp). 64 bytes below the 64-aligned xsave
     * area, so the call is 16-aligned; add rsp,0x40 after it, before the xrstor reads [rsp]. */
    static const unsigned char regs24[] = {0x41,0x56, 0x41,0x55, 0x41,0x54, 0xff,0x75,0x00, 0x53,
                                           0xff,0x75,0xe8, 0xff,0x75,0xf0, 0xff,0x75,0xf8,
                                           0x48,0x89,0xe6, 0x48,0x8d,0x55,0x08};
    static const unsigned char regs_drop[] = {0x48,0x83,0xc4,0x40};
    unsigned char *stub = allocate(page_size), *p = stub, *entry[3];
    for (unsigned i = 0; i < 3; ++i) {
        entry[i] = p;
        p = async_guard_emit(p, site[i].expect, 4);                      /* the load */
        p = async_guard_emit(p, site[i].reg_test, 3);
        *p++ = guard_mode == 2 ? 0xeb : 0x74;                            /* jz skip (2: jmp, test only) */
        unsigned char *jz = p++;
        p = async_guard_emit(p, site[i].expect + 4, site[i].length - 4u);
        p = async_guard_jmp_abs(p, (uintptr_t)image + site[i].back);
        *jz = (unsigned char)(p - (jz + 1));
        p = async_guard_emit(p, save, sizeof(save));
        p = async_guard_emit(p, regs24, sizeof(regs24));                 /* async guard detail: registers, rsi, rdx */
        p = async_guard_abs(p, 0xbf, 2 + i, 0);                          /* rdi = site */
        p = async_guard_abs(p, 0xb8, (uintptr_t)async_guard_note, 0xd0);
        p = async_guard_emit(p, regs_drop, sizeof(regs_drop));
        p = async_guard_emit(p, restore, sizeof(restore));
        p = async_guard_jmp_abs(p, (uintptr_t)image + site[i].skip);
    }
    /* site 5: cmp eax,[rdx+0x31e38]; jae skip; mov r12,[rcx+rax*8]; test r12,r12; jz skip;
     * lea rdi,[r12+0x10]; jmp back; skip: note; mov byte [rbp+r15-0x440],0; mov r14,[rbp-0x4f8];
     * inc r15; jmp 0xc4c7f9 */
    static const unsigned char cmp5[] = {0x3b,0x82,0x38,0x1e,0x03,0x00};
    static const unsigned char mark5[] = {0x42,0xc6,0x84,0x3d,0xc0,0xfb,0xff,0xff,0x00,
                                          0x4c,0x8b,0xb5,0x08,0xfb,0xff,0xff,
                                          0x49,0xff,0xc7};
    unsigned char *const entry5 = p;
    p = async_guard_emit(p, cmp5, sizeof(cmp5));
    *p++ = guard_mode == 2 ? 0xeb : 0x73;                                /* jae skip (2: jmp, test only) */
    unsigned char *const jae5 = p++;
    p = async_guard_emit(p, expect5, 4);                                 /* the load */
    static const unsigned char test5[] = {0x4d,0x85,0xe4, 0x74,0x00};    /* test r12,r12; jz skip */
    p = async_guard_emit(p, test5, sizeof(test5));
    unsigned char *const jz5 = p - 1;
    p = async_guard_emit(p, expect5 + 4, 5);                             /* lea rdi,[r12+0x10] */
    p = async_guard_jmp_abs(p, (uintptr_t)image + back5);
    *jae5 = (unsigned char)(p - (jae5 + 1));
    *jz5 = (unsigned char)(p - (jz5 + 1));
    p = async_guard_emit(p, save, sizeof(save));
    p = async_guard_emit(p, regs24, sizeof(regs24));
    p = async_guard_abs(p, 0xbf, 5, 0);                                  /* rdi = site */
    p = async_guard_abs(p, 0xb8, (uintptr_t)async_guard_note, 0xd0);
    p = async_guard_emit(p, regs_drop, sizeof(regs_drop));
    p = async_guard_emit(p, restore, sizeof(restore));
    p = async_guard_emit(p, mark5, sizeof(mark5));
    p = async_guard_jmp_abs(p, (uintptr_t)image + skip5);
    if ((size_t)(p - stub) > page_size) fail("async guard: stub too large");
    const unsigned char *const entries[4] = {entry[0], entry[1], entry[2], entry5};
    const uint64_t at[4] = {site[0].at, site[1].at, site[2].at, at5};
    const unsigned length[4] = {site[0].length, site[1].length, site[2].length, 9};
    int32_t relative[4];
    for (unsigned i = 0; i < 4; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)entries[i] - (int64_t)(uintptr_t)(image + at[i] + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Async guard: extra lookups unavailable (outside relative-jump range)\n");
            return;
        }
        relative[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    for (unsigned i = 0; i < 4; ++i) {
        image[at[i]] = 0xe9;
        memcpy(image + at[i] + 1, &relative[i], 4);
        memset(image + at[i] + 5, 0x90, length[i] - 5u);
    }
    printf("Async guard: ready (4 more pool lookups, #93%s)\n", guard_mode == 2 ? ", TEST: skipping every record" : "");
}

/* Re-init lock (load crash #19, divide by zero at 0x149a1a0; TLG_REINIT_LOCK: 1 fix, the default;
 * 0 off). The main thread's job update re-inits a buffer wrapper (0xe44a80 from 0xe60c0f or
 * 0xe60dd2): its reset (0xe43620) drops the wrapper's node (+0x38) and clears its SRV/UAV bits
 * (+0x5c & 0x10) and extra bind flags (+0x60); the caller puts the flags back only after the
 * re-init returns (0xe60c1e, 0xe60de1). A render-thread consume (0xee5130) that refreshes the job
 * in that gap finds no node and builds one (0xc45170) from the half state: the buffer gets no
 * STRUCTURED flag while the view keeps the structured format 0, and the view create (0x14999e0)
 * divides by an element size of 0. Failing that view is no fix: the consume then stores the
 * missing node and reads it (0xee6f01). So both sides take one lock, as the game's own source would
 * have to: the job update from the re-init call until the flags are back, each of the consume's 8
 * node builds from the build until the node is stored (the call to 0xe44c50 right after). Re-inits
 * and node builds happen at loads, so the lock is almost never contended; a wait over 1 s goes on
 * without the lock and says so, so it can never hang the game. */
static uint32_t reinit_owner;   /* thread id holding the lock, 0 = free */
static unsigned reinit_depth;   /* nested takes by the owner */
static int64_t reinit_waits;

static ABI void reinit_lock(void) {
    const uint32_t self = host_thread_id();
    if (__atomic_load_n(&reinit_owner, __ATOMIC_RELAXED) == self) {
        ++reinit_depth;
        return;
    }
    uint64_t start = 0;
    for (unsigned spin = 0;; ++spin) {
        uint32_t free_ = 0;
        if (__atomic_compare_exchange_n(&reinit_owner, &free_, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        if (spin < 100) {
            __builtin_ia32_pause();
            continue;
        }
        if (!start) start = host_ticks_ms();
        const uint64_t waited = host_ticks_ms() - start;
        if (waited > 1000) {
            printf("Re-init lock: thread %u gave up after %" PRIu64 " ms (held by thread %u), going on without it\n",
                   self, waited, __atomic_load_n(&reinit_owner, __ATOMIC_RELAXED));
            return;
        }
        host_sleep_ms(spin < 1000 ? 0 : 1);
    }
    if (!start) return;
    const int64_t n = __atomic_add_fetch(&reinit_waits, 1, __ATOMIC_RELAXED);
    if (n <= 20 || !(n % 100))
        printf("Re-init lock: thread %u waited %" PRIu64 " ms for a buffer re-init (%" PRId64 " so far)\n", self,
               host_ticks_ms() - start, n);
}
static ABI void reinit_unlock(void) {
    if (__atomic_load_n(&reinit_owner, __ATOMIC_RELAXED) != host_thread_id()) return;   /* gave up */
    if (reinit_depth) {
        --reinit_depth;
        return;
    }
    __atomic_store_n(&reinit_owner, 0, __ATOMIC_RELEASE);
}
/* push the 6 argument registers; sub rsp, 8; movabs rax, hook; call rax; add rsp, 8; pop them;
 * movabs rax, next; jmp rax (entered by the site's call, so next sees the site's arguments) */
static void reinit_stub(unsigned char *stub, uintptr_t hook, uintptr_t next) {
    static const unsigned char body[48] = {0x57, 0x56, 0x52, 0x51, 0x41,0x50, 0x41,0x51, 0x48,0x83,0xec,0x08,
        0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0, 0x48,0x83,0xc4,0x08, 0x41,0x59, 0x41,0x58, 0x59, 0x5a, 0x5e, 0x5f,
        0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0};
    memcpy(stub, body, sizeof(body));
    memcpy(stub + 14, &hook, 8);
    memcpy(stub + 38, &next, 8);
}
static void install_reinit_lock(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_REINIT_LOCK");
    if (mode && !strtoul(mode, NULL, 0)) return;
    /* each site is a call: stubs 0 and 1 take the lock and go on to the call's target, stub 2
     * releases it first */
    static const struct { uint64_t site, target; unsigned stub; } calls[] = {
        {0xe60c0f, 0xe44a80, 0}, {0xe60dd2, 0xe44a80, 0},   /* job update: the re-init */
        {0xee5240, 0xc45170, 1}, {0xee64d0, 0xc45170, 1}, {0xee6660, 0xc45170, 1}, {0xee67f0, 0xc45170, 1},
        {0xee6975, 0xc45170, 1}, {0xee6af5, 0xc45170, 1}, {0xee6c75, 0xc45170, 1}, {0xee6df3, 0xc45170, 1},
        {0xee525c, 0xe44c50, 2}, {0xee64ee, 0xe44c50, 2}, {0xee667e, 0xe44c50, 2}, {0xee680e, 0xe44c50, 2},
        {0xee6993, 0xe44c50, 2}, {0xee6b13, 0xe44c50, 2}, {0xee6c93, 0xe44c50, 2}, {0xee6e11, 0xe44c50, 2}};
    /* job update: or [r12+0x5c], ebx (the flags back), made a call to stub 3 */
    static const unsigned char flags_back[5] = {0x41,0x09,0x5c,0x24,0x5c};
    static const uint64_t restores[2] = {0xe60c1e, 0xe60de1};
    const unsigned ncalls = sizeof(calls) / sizeof(calls[0]);
    for (unsigned i = 0; i < ncalls; ++i) {
        int32_t relative;
        if (!mapped(segments, count, calls[i].site, 5) || image[calls[i].site] != 0xe8) goto mismatch;
        memcpy(&relative, image + calls[i].site + 1, 4);
        if (calls[i].site + 5 + (int64_t)relative != calls[i].target) goto mismatch;
    }
    for (unsigned i = 0; i < 2; ++i)
        if (!mapped(segments, count, restores[i], 5) || memcmp(image + restores[i], flags_back, 5)) goto mismatch;
    unsigned char *stub = allocate(page_size);
    reinit_stub(stub, (uintptr_t)reinit_lock, (uintptr_t)image + 0xe44a80);
    reinit_stub(stub + 64, (uintptr_t)reinit_lock, (uintptr_t)image + 0xc45170);
    reinit_stub(stub + 128, (uintptr_t)reinit_unlock, (uintptr_t)image + 0xe44c50);
    /* or [r12+0x5c], ebx; push rax, rcx, rdx, rsi, rdi, r8-r11; movabs rax, unlock; call rax; pop them;
     * ret (the code after only overwrites the flags) */
    static const unsigned char back[44] = {0x41,0x09,0x5c,0x24,0x5c, 0x50, 0x51, 0x52, 0x56, 0x57, 0x41,0x50,
        0x41,0x51, 0x41,0x52, 0x41,0x53, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0, 0x41,0x5b, 0x41,0x5a, 0x41,0x59,
        0x41,0x58, 0x5f, 0x5e, 0x5a, 0x59, 0x58, 0xc3};
    const uintptr_t unlock = (uintptr_t)reinit_unlock;
    memcpy(stub + 192, back, sizeof(back));
    memcpy(stub + 212, &unlock, 8);
    for (unsigned i = 0; i < ncalls + 2; ++i) {
        const uint64_t site = i < ncalls ? calls[i].site : restores[i - ncalls];
        const int64_t delta = (int64_t)(uintptr_t)(stub + 64 * (i < ncalls ? calls[i].stub : 3)) -
                              (int64_t)(uintptr_t)(image + site + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Re-init lock: unavailable (outside relative-call range)\n");
            return;
        }
    }
    protect(stub, page_size, 5);
    for (unsigned i = 0; i < ncalls + 2; ++i) {
        const uint64_t site = i < ncalls ? calls[i].site : restores[i - ncalls];
        const int32_t relative = (int32_t)((int64_t)(uintptr_t)(stub + 64 * (i < ncalls ? calls[i].stub : 3)) -
                                           (int64_t)(uintptr_t)(image + site + 5));
        image[site] = 0xe8;
        memcpy(image + site + 1, &relative, 4);
    }
    printf("Re-init lock: ready\n");
    return;
mismatch:
    printf("Re-init lock: unavailable (code signature mismatch)\n");
}

/* Trico copy guard (boot crash: read of 0x478 at 0xe19214, issue #37; TLG_TRICO_GUARD: 1 fix, the
 * default; 0 off). The per-frame copy of scene data (0xe15db0, run as a job by the flip task) finds
 * the object named "Condor" by name and asks it for its model part (0xd73040), with no check for
 * "none". A Lua Clone (0xd8a050) running as another job adds Trico's parts while that copy runs:
 * crashes found Trico with 4 of its 20 parts (all 20 100 ms later), already marked ready
 * (+0x16 & 2), so the ready bit does not tell. Every later read in the copy is checked by the game
 * (bone count, bone lookup, missing bone); the model part is the one that is not. The call to
 * 0xd73040 now goes through a stub: a part, the copy goes on; none, it leaves for the copy's own
 * "no Trico" path (0xe19320, the code a missing Trico takes; it only uses r12, r15 and rax), so
 * that frame has no Trico bones and the next frame has them. */
static int64_t trico_guard_skips;

static ABI void trico_guard_skip(void) {
    const int64_t n = __atomic_add_fetch(&trico_guard_skips, 1, __ATOMIC_RELAXED);
    if (n <= 10 || !(n % 1000))
        printf("Trico guard: skipped a Trico without its model part yet (%" PRId64 " so far)\n", n);
}
static void install_trico_guard(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_TRICO_GUARD");
    if (mode && !strtoul(mode, NULL, 0)) return;
    static const uint64_t site = 0xe1920f, target = 0xd73040, no_trico = 0xe19320;
    /* mov rdi, rbx; call 0xd73040; cmp dword [rax+0x478], 0 */
    static const unsigned char before[3] = {0x48,0x89,0xdf}, after[7] = {0x83,0xb8,0x78,0x04,0x00,0x00,0x00};
    int32_t relative;
    if (!mapped(segments, count, site - 3, 15) || memcmp(image + site - 3, before, 3) || image[site] != 0xe8 ||
        memcmp(image + site + 5, after, 7))
        goto mismatch;
    memcpy(&relative, image + site + 1, 4);
    if (site + 5 + (int64_t)relative != target) goto mismatch;
    /* sub rsp, 8; movabs rax, target; call rax; add rsp, 8; test rax, rax; jz skip; ret;
     * skip: add rsp, 8 (the site's return); movabs rax, trico_guard_skip; call rax; movabs rax, no_trico; jmp rax */
    static const unsigned char body[54] = {0x48,0x83,0xec,0x08, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0,
        0x48,0x83,0xc4,0x08, 0x48,0x85,0xc0, 0x74,0x01, 0xc3,
        0x48,0x83,0xc4,0x08, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0};
    unsigned char *stub = allocate(page_size);
    const uintptr_t to_target = (uintptr_t)image + target, to_skip = (uintptr_t)trico_guard_skip,
                    to_no_trico = (uintptr_t)image + no_trico;
    memcpy(stub, body, sizeof(body));
    memcpy(stub + 6, &to_target, 8);
    memcpy(stub + 32, &to_skip, 8);
    memcpy(stub + 44, &to_no_trico, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Trico guard: unavailable (outside relative-call range)\n");
        return;
    }
    protect(stub, page_size, 5);
    relative = (int32_t)delta;
    memcpy(image + site + 1, &relative, 4);
    printf("Trico guard: ready\n");
    return;
mismatch:
    printf("Trico guard: unavailable (code signature mismatch)\n");
}

/* #122: the large actors' (boy, Trico) height pull in 0x177f1e0 moves the body k * (target_y - y)
 * per FRAME (k = obj+0x560, 0.4; or 1.0 from 0x24eed30 inside the 1 cm dead band). The pull becomes
 * the physics proxy's velocity (pull / dt, 0x177c8dd), so above 30 FPS it pushes harder: 4x at
 * 120, which pins the boy under the slanted rock in s13 _055_Tunnel_Switch and he can't crouch
 * through. A stub after both k branches (0x1781f82) scales k to the frame time, so the pull per
 * second matches 30 FPS: s = dt * 30; k < 1: 1 - (1 - k)^s, k >= 1: s * k. At 30 FPS and below
 * nothing changes. TLG_HEIGHT_PULL=0 turns it off. */
static int64_t height_pull_scaled;

static ABI float height_pull_gain(float k) {
    const char *game = *(char **)(image + 0x59a1b40);
    const char *mgr = game ? *(char **)(game + 0xb0) : NULL;
    const float dt = mgr ? *(const float *)(mgr + 0x39c) : 0.0f;
    if (!(dt > 0.0f && dt < 1.0f / 30.0f) || !(k > 0.0f)) return k;
    const int64_t n = __atomic_add_fetch(&height_pull_scaled, 1, __ATOMIC_RELAXED);
    if (n == 1 || !(n % 1000000))
        printf("Height pull: scaled to the frame time (%" PRId64 " so far, dt %.4f)\n", n, dt);
    const float s = dt * 30.0f;
    return k >= 1.0f ? s * k : 1.0f - powf(1.0f - k, s);
}
static void install_height_pull_fix(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_HEIGHT_PULL");
    if (mode && !strtoul(mode, NULL, 0)) return;
    static const uint64_t site = 0x781f82, back = 0x781f8b;
    /* vmovss xmm2, [rsp+0xb0]: replayed at the stub start, before rsp moves */
    static const unsigned char expect[9] = {0xc5,0xfa,0x10,0x94,0x24,0xb0,0x00,0x00,0x00};
    if (!mapped(segments, count, site, 9) || memcmp(image + site, expect, 9)) {
        printf("Height pull: unavailable (code signature mismatch)\n");
        return;
    }
    unsigned char *stub = allocate(page_size), *s = stub;
    memcpy(s, expect, 9); s += 9;
    /* lea rsp, [rsp-128] (red zone); push rax rcx rdx rsi rdi r8-r11; sub rsp, 0x108 */
    static const unsigned char pre[] = {0x48,0x8d,0x64,0x24,0x80,
        0x50,0x51,0x52,0x56,0x57,0x41,0x50,0x41,0x51,0x41,0x52,0x41,0x53, 0x48,0x81,0xec,0x08,0x01,0x00,0x00};
    memcpy(s, pre, sizeof pre); s += sizeof pre;
    for (int r = 0, slot = 0; r < 16; r++) {                  /* movups [rsp+slot*16], xmmR (not xmm1 = k) */
        if (r == 1) continue;
        *s++ = 0x0f; if (r >= 8) { s[-1] = 0x44; *s++ = 0x0f; }
        *s++ = 0x11; *s++ = (unsigned char)(0x84 | ((r & 7) << 3)); *s++ = 0x24;
        const int32_t off = slot++ * 16; memcpy(s, &off, 4); s += 4;
    }
    *s++ = 0x0f; *s++ = 0x28; *s++ = 0xc1;                    /* movaps xmm0, xmm1 */
    *s++ = 0x48; *s++ = 0xb8; const uintptr_t fn = (uintptr_t)height_pull_gain; memcpy(s, &fn, 8); s += 8;
    *s++ = 0xff; *s++ = 0xd0;                                 /* call rax */
    *s++ = 0x0f; *s++ = 0x28; *s++ = 0xc8;                    /* movaps xmm1, xmm0 */
    for (int r = 0, slot = 0; r < 16; r++) {                  /* movups xmmR, [rsp+slot*16] */
        if (r == 1) continue;
        *s++ = 0x0f; if (r >= 8) { s[-1] = 0x44; *s++ = 0x0f; }
        *s++ = 0x10; *s++ = (unsigned char)(0x84 | ((r & 7) << 3)); *s++ = 0x24;
        const int32_t off = slot++ * 16; memcpy(s, &off, 4); s += 4;
    }
    /* add rsp, 0x108; pop r11-r8 rdi rsi rdx rcx rax; lea rsp, [rsp+128]; jmp [rip] */
    static const unsigned char post[] = {0x48,0x81,0xc4,0x08,0x01,0x00,0x00,
        0x41,0x5b,0x41,0x5a,0x41,0x59,0x41,0x58,0x5f,0x5e,0x5a,0x59,0x58,
        0x48,0x8d,0xa4,0x24,0x80,0x00,0x00,0x00, 0xff,0x25,0x00,0x00,0x00,0x00};
    memcpy(s, post, sizeof post); s += sizeof post;
    const uintptr_t to_back = (uintptr_t)image + back; memcpy(s, &to_back, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Height pull: unavailable (outside relative-jump range)\n");
        return;
    }
    protect(stub, page_size, 5);
    const int32_t relative = (int32_t)delta;
    image[site] = 0xe9; memcpy(image + site + 1, &relative, 4);
    memset(image + site + 5, 0x90, 4);
    printf("Height pull: ready\n");
}

/* s06 tail catch / s10 bridge: the slow motion runs capped at 30 FPS, but the unlocked mode's raw
 * game step (#97 game_step_raw, tlg_patches.py) still replaces SmoothDeltaTime's rounded 1/360 s
 * step there, and the boy then falls short of Trico's tail (the pure 30 FPS mode and unlocked
 * without game_step_raw both catch it). While the cap runs (tlg_slowmo_game_step, tlg_lua.cpp)
 * a stub at the patched site runs the game's own rounding again; otherwise the raw step stays.
 * Installed only when the game_step_raw bytes are there (unlocked mode). */
extern volatile unsigned char tlg_slowmo_game_step;

/* Async check (#94, the cause behind the async guard sites; TLG_ASYNC_CHECK: 0 off, 1 log only,
 * 2 fix). One FrameData (stage + 0x28) carries the pool tables the async results point into.
 * Each frame the stage's side tick (0x2530a0) resets it (0xdfdea0) and refills it, the kick task
 * calls BeginRecording (0xc49540, flag 1), and the read task (0x2558a0) queues a job that runs the
 * reader (0xc4c570). All three take the stage lock (stage + 0x38), but the read task holds it only
 * while it queues: the reader itself runs later on a worker with no lock, so nothing stops the next
 * frame's reset from emptying and refilling the tables before or while the reader walks them. The
 * check counts each such ordering; mode 2 makes the reset wait (at most 1 s) while a reader is
 * queued or running on that FrameData, so the reader always sees the tables its results were made
 * for. TLG_ASYNC_CHECK_DELAY=ms with TLG_ASYNC_CHECK_EVERY=n (test only) holds every n-th reader
 * that long at its start, to force the overlap. */
static int async_check_mode;
static unsigned async_check_delay_ms, async_check_every = 1;
static int async_check_state_lock;
static uint64_t async_check_fd;            /* the FrameData of the kick and the reader */
static int64_t ac_version, ac_kick_version = -1, ac_read_version;
static int ac_kicked, ac_queued, ac_active;
static uint64_t ac_queue_us, ac_read_us, ac_summary_us;
static uint32_t ac_kick_count_a, ac_read_count_a;
static int64_t ac_kicks, ac_queues, ac_reads, ac_resets, ac_other_resets, ac_foreign_reads;
static int64_t ac_reset_during_read, ac_reset_queued, ac_reset_kicked, ac_read_moved, ac_delays;
static int64_t ac_fix_waits, ac_fix_timeouts, ac_events;
static uint64_t ac_max_read_us, ac_max_queue_us, ac_max_wait_us;

static uint64_t async_check_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static void async_check_take(void) {
    while (__atomic_exchange_n(&async_check_state_lock, 1, __ATOMIC_ACQUIRE)) __builtin_ia32_pause();
}
static void async_check_give(void) { __atomic_store_n(&async_check_state_lock, 0, __ATOMIC_RELEASE); }
static uint32_t async_check_count_a(uint64_t fd) {   /* table A's pool count, FrameData + 0x31e38 */
    uint32_t n = 0;
    return fd && async_guard_peek(&n, fd + 0x31e38, 4) == 4 ? n : 0xffffffffu;
}
static int async_check_log_now(void) {   /* the first 20 events, then every power of two */
    const int64_t n = __atomic_add_fetch(&ac_events, 1, __ATOMIC_RELAXED);
    return n <= 20 || !(n & (n - 1));
}
/* The GPU layer's view of the copies into the staging list A and of the reads of it
 * (vk_rasterizer.cpp, buffer_cache.cpp): which path each took. */
extern volatile uint64_t tlg_async_watch_lo, tlg_async_watch_hi;
extern volatile uint64_t tlg_async_watch_copy[8], tlg_async_watch_read[4];
static uint64_t ac_ctr_addr, ac_read_faults0, ac_ctr_faults0;
static int64_t ac_reads_records, ac_reads_records_nofault, ac_reads_faulted;
extern volatile uint64_t tlg_async_watch_ctr;
extern volatile int tlg_async_gpu_last;
extern volatile uint64_t tlg_async_gpu_events[2];
void tlg_async_print_gpu_bit_stacks(void);
static int64_t ac_reads_marked_nofault;
/* TEST (PR #170 proof): the three pool lists' counts (A +0x31e38, B +0x31e50, C +0x31e68) at the kick,
 * at the read's start and end, and whether the reader's FrameData is the one the game builds now. */
static uint32_t ac_cnt_kick[3], ac_cnt_start[3];
static int64_t ac_kick_in_read, ac_kick_other_in_read, ac_kick_queued, ac_read_end_building, ac_kicks_at_start;
static int64_t ac_reads_overrun;
static uint64_t ac_read_device;
/* Did our GPU thread reach this kick's copy into staging list A before the reader started? The
 * copy count (CPU shortcut + GPU path) at the kick vs at the reader's start and end. */
static uint64_t ac_copies_at_kick;
static int64_t ac_read_before_copy, ac_end_before_copy, ac_lag_lines;
/* Lag, confirmed: the read started before our GPU thread reached its kick's copy, and that copy
 * did come before the next kick (so the kick really had one and the read used older staging). */
static int ac_pending_lag;
static uint64_t ac_pending_lag_copies;
static int64_t ac_lag_confirmed;
/* TEST fix TLG_ASYNC_SYNC=<timeout us>: the reader first waits until our GPU thread has worked
 * through all compute work submitted before it (its kick's copy into staging included). */
static int64_t ac_sync_timeout_us, ac_sync_waits, ac_sync_waited, ac_sync_timeouts, ac_sync_us_total, ac_sync_us_max;
static uint64_t async_check_copies(void) { return tlg_async_watch_copy[0] + tlg_async_watch_copy[1]; }
static int64_t ac_b_reads, ac_b_records, ac_b_bad, ac_b_newest, ac_b_other_more, ac_b_lines, ac_b_nomap;
static int64_t ac_b_hist[4]; /* largest pool index in a read vs the table count: -1 newest, -2, -3.., below */
static int64_t ac_cnt_grew_before[3], ac_cnt_grew_during[3], ac_cnt_shrank[3], ac_cnt_lines, ac_read_building;
static void async_check_counts(uint64_t fd, uint32_t out[3]) {
    for (int t = 0; t < 3; ++t) {
        uint32_t n = 0xffffffffu;
        if (fd) async_guard_peek(&n, fd + 0x31e38 + 0x18 * (uint64_t)t, 4);
        out[t] = n;
    }
}
static uint64_t async_check_building_fd(void) {
    uint64_t g = 0, fd = 0; uint32_t i = 0;
    if (async_guard_peek(&g, (uint64_t)(uintptr_t)(image + 0x59a1b40), 8) != 8 || !g) return 0;
    if (async_guard_peek(&i, g + 0x88, 4) != 4 || i > 8) return 0;
    return async_guard_peek(&fd, g + 0x58 + 8 * (uint64_t)i, 8) == 8 ? fd : 0;
}
/* the counter source at the kick (+0x84 GDS slot, +0x88 CPU value) and what the reads found */
static int32_t ac_kick_slot = -3, ac_kick_value = -3, ac_read_slot, ac_read_value;
static int64_t ac_kicks_gds, ac_bad_reads, ac_bad_records, ac_records_total, ac_slot_lines;
static uint32_t ac_max_count;
/* A JsCompute buffer resource: its guest address and size (AsyncCopyResource's layout). */
static uint64_t async_check_res(uint64_t res, uint64_t *size) {
    if (!res || *(volatile int32_t *)(res + 0x124) != 1) return 0;
    const uint32_t lo = *(volatile uint32_t *)(res + 0x60), hi = *(volatile uint32_t *)(res + 0x64);
    const uint64_t bytes = (uint64_t)((hi >> 16) & 0x3fff) * *(volatile uint32_t *)(res + 0x68);
    if (size) *size = bytes && bytes <= (64u << 20) ? bytes : 0x10000;
    return lo | ((uint64_t)(hi & 0xfff) << 32);
}
static void async_check_summary(uint64_t now, int force) {
    if (!force && now - ac_summary_us < 60000000u) return;
    ac_summary_us = now;
    printf("Async check: t=%.3f s; %" PRId64 " kicks, %" PRId64 " queued, %" PRId64 " reads, %" PRId64
           " resets (%" PRId64 " of other frame data); reset while the reader ran %" PRId64 ", while queued %" PRId64
           ", after the kick %" PRId64 "; tables moved under a reader %" PRId64 "; longest read %.1f ms, longest queue %.1f ms",
           now / 1e6, ac_kicks, ac_queues, ac_reads, ac_resets, ac_other_resets, ac_reset_during_read, ac_reset_queued,
           ac_reset_kicked, ac_read_moved, ac_max_read_us / 1e3, ac_max_queue_us / 1e3);
    if (async_check_mode == 2)
        printf("; fix: %" PRId64 " waits (longest %.1f ms), %" PRId64 " gave up", ac_fix_waits, ac_max_wait_us / 1e3,
               ac_fix_timeouts);
    if (ac_delays) printf("; TEST delays %" PRId64, ac_delays);
    if (ac_foreign_reads) printf("; %" PRId64 " reads of other frame data", ac_foreign_reads);
    printf("; pool lists A/B/C grew kick->read %" PRId64 "/%" PRId64 "/%" PRId64 ", during a read %" PRId64 "/%" PRId64
           "/%" PRId64 ", shrank %" PRId64 "/%" PRId64 "/%" PRId64 "; reads of the FrameData being built %" PRId64,
           ac_cnt_grew_before[0], ac_cnt_grew_before[1], ac_cnt_grew_before[2], ac_cnt_grew_during[0],
           ac_cnt_grew_during[1], ac_cnt_grew_during[2], ac_cnt_shrank[0], ac_cnt_shrank[1], ac_cnt_shrank[2],
           ac_read_building);
    printf("; kicks while a read ran %" PRId64 " (of other frame data %" PRId64 "), while one was queued %" PRId64
           "; reads with a kick before their end %" PRId64 "; reads ending on the FrameData being built %" PRId64,
           ac_kick_in_read, ac_kick_other_in_read, ac_kick_queued, ac_reads_overrun, ac_read_end_building);
    printf("; table B: reads with results %" PRId64 " (%" PRId64 " results, %" PRId64 " with a pool past the end or "
           "empty, staging not found %" PRId64 "); largest pool used = newest pool %" PRId64 ", one below %" PRId64
           ", two below %" PRId64 ", further %" PRId64 "; other FrameData had more B pools %" PRId64 " (reads using exactly the newest pool %" PRId64 ")",
           ac_b_reads, ac_b_records, ac_b_bad, ac_b_nomap, ac_b_hist[0], ac_b_hist[1], ac_b_hist[2], ac_b_hist[3],
           ac_b_other_more, ac_b_newest);
    printf("; reads that started before our GPU thread reached their kick's copy %" PRId64 ", still not reached at "
           "the end %" PRId64 ", confirmed (the copy came before the next kick) %" PRId64,
           ac_read_before_copy, ac_end_before_copy, ac_lag_confirmed);
    if (ac_sync_timeout_us)
        printf("; reader waits for compute: %" PRId64 " calls, %" PRId64 " had to wait, %" PRId64 " timed out, "
               "%.1f ms in total, longest %.2f ms", ac_sync_waits, ac_sync_waited, ac_sync_timeouts,
               ac_sync_us_total / 1000.0, ac_sync_us_max / 1000.0);
    printf("; staging list A: copies %" PRIu64 " on the CPU, %" PRIu64 " on the GPU (source GPU-written %" PRIu64
           ", not %" PRIu64 "; staging already GPU-written %" PRIu64 ", %.1f MB); faults %" PRIu64 " eager, %" PRIu64
           " other; reads with records %" PRId64 " (%" PRId64 " without a fault on the list), reads with a fault %" PRId64,
           tlg_async_watch_copy[0], tlg_async_watch_copy[1], tlg_async_watch_copy[2], tlg_async_watch_copy[3],
           tlg_async_watch_copy[4], tlg_async_watch_copy[5] / 1e6, tlg_async_watch_read[0], tlg_async_watch_read[1],
           ac_reads_records, ac_reads_records_nofault, ac_reads_faulted);
    printf("; count: kicks with a GDS counter %" PRId64 ", copies into it %" PRIu64 " from GDS, %" PRIu64
           " other; faults on it %" PRIu64 " eager, %" PRIu64 " other; records read %" PRId64 " (largest count %u); "
           "reads with a pool past the end %" PRId64 " (%" PRId64 " records)",
           ac_kicks_gds, tlg_async_watch_copy[6], tlg_async_watch_copy[7], tlg_async_watch_read[2],
           tlg_async_watch_read[3], ac_records_total, ac_max_count, ac_bad_reads, ac_bad_records);
    printf("; list page GPU mark set %" PRIu64 " cleared %" PRIu64 "; reads with records, no fault and the mark still "
           "set %" PRId64, tlg_async_gpu_events[1], tlg_async_gpu_events[0], ac_reads_marked_nofault);
    printf("\n");
    tlg_async_print_gpu_bit_stacks();
}
static ABI void async_check_reset(uint64_t fd) {
    if (!fd || fd != __atomic_load_n(&async_check_fd, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&ac_other_resets, 1, __ATOMIC_RELAXED);
        return;
    }
    uint64_t waited = 0;
    if (async_check_mode == 2 && (__atomic_load_n(&ac_queued, __ATOMIC_ACQUIRE) || __atomic_load_n(&ac_active, __ATOMIC_ACQUIRE))) {
        const uint64_t start = async_check_us();
        for (unsigned spin = 0;; ++spin) {
            if (!__atomic_load_n(&ac_queued, __ATOMIC_ACQUIRE) && !__atomic_load_n(&ac_active, __ATOMIC_ACQUIRE)) break;
            waited = async_check_us() - start;
            if (waited > 1000000u) {
                ++ac_fix_timeouts;
                printf("Async check: fix gave up after %.1f ms (queued %d, running %d), reset goes on\n", waited / 1e3,
                       ac_queued, ac_active);
                break;
            }
            if (spin < 200) __builtin_ia32_pause();
            else host_sleep_ms(spin < 2000 ? 0 : 1);
        }
        ++ac_fix_waits;
        if (waited > ac_max_wait_us) ac_max_wait_us = waited;
    }
    async_check_take();
    ++ac_version;
    ++ac_resets;
    const char *what = NULL;
    if (ac_active) what = "while the reader ran", ++ac_reset_during_read;
    else if (ac_queued) what = "after the reader was queued, before it started", ++ac_reset_queued;
    else if (ac_kicked) what = "after the kick, before the reader was queued", ++ac_reset_kicked;
    const uint32_t kick_a = ac_kick_count_a;
    async_check_give();
    if (what && async_check_log_now())
        printf("Async check: frame data reset %s (t=%.3f s, thread %u, table A had %u pools at the kick, %u now%s)\n",
               what, async_check_us() / 1e6, host_thread_id(), kick_a, async_check_count_a(fd),
               waited ? ", fix waited first" : "");
}
static ABI void async_check_kick(uint64_t device, uint64_t fd, uint64_t flag) {
    if (!fd || !(flag & 0xff)) return;
    if (device) {
        uint64_t size = 0, src_size = 0, ctr_size = 0;
        const uint64_t list = async_check_res(*(volatile uint64_t *)(device + 0x26f0), &size);
        const uint64_t src = async_check_res(*(volatile uint64_t *)(device + 0x26e8), &src_size);
        const uint64_t ctr = async_check_res(*(volatile uint64_t *)(device + 0x26f8), &ctr_size);
        if (list && (list != tlg_async_watch_lo || ctr != ac_ctr_addr)) {
            const uint64_t csrc = *(volatile uint64_t *)(device + 0x2708);
            printf("Async check: staging list A at %#" PRIx64 " (%" PRIu64 " bytes) from %#" PRIx64 " (%" PRIu64
                   " bytes); its count at %#" PRIx64 ", counter slot %d value %d\n",
                   list, size, src, src_size, ctr, csrc ? *(volatile int32_t *)(csrc + 0x84) : -2,
                   csrc ? *(volatile int32_t *)(csrc + 0x88) : -2);
            tlg_async_watch_hi = 0;
            tlg_async_watch_lo = list;
            tlg_async_watch_hi = list + size;
            ac_ctr_addr = ctr;
            tlg_async_watch_ctr = ctr;
        }
        const uint64_t csrc = *(volatile uint64_t *)(device + 0x2708);
        const int32_t slot = csrc ? *(volatile int32_t *)(csrc + 0x84) : -2;
        const int32_t value = csrc ? *(volatile int32_t *)(csrc + 0x88) : -2;
        if (slot != -1) __atomic_add_fetch(&ac_kicks_gds, 1, __ATOMIC_RELAXED);
        if ((slot != ac_kick_slot || value != ac_kick_value) && ac_slot_lines < 60) {
            ++ac_slot_lines;
            printf("Async check: counter source now slot %d value %d (was %d %d) at kick %" PRId64 ", t=%.3f s\n", slot,
                   value, ac_kick_slot, ac_kick_value, ac_kicks + 1, async_check_us() / 1e6);
        }
        ac_kick_slot = slot;
        ac_kick_value = value;
    }
    async_check_take();
    if (ac_active > 0) { ++ac_kick_in_read; if (fd != async_check_fd) ++ac_kick_other_in_read; }
    if (ac_queued > 0) ++ac_kick_queued;
    if (async_check_fd != fd) __atomic_store_n(&async_check_fd, fd, __ATOMIC_RELAXED);
    ++ac_kicks;
    ac_kick_version = ac_version;
    ac_kicked = 1;
    ac_kick_count_a = async_check_count_a(fd);
    async_check_counts(fd, ac_cnt_kick);
    if (ac_pending_lag && async_check_copies() > ac_pending_lag_copies) ++ac_lag_confirmed;
    ac_pending_lag = 0;
    ac_copies_at_kick = async_check_copies();
    async_check_give();
}
static ABI void async_check_queue(void) {
    async_check_take();
    ++ac_queues;
    __atomic_add_fetch(&ac_queued, 1, __ATOMIC_RELEASE);
    ac_queue_us = async_check_us();
    async_check_give();
}
static ABI void async_check_read_start(uint64_t device, uint64_t fd) {
    ac_read_device = device;
    if (ac_sync_timeout_us) {
        int64_t w = tlg_compute_wait_submitted(ac_sync_timeout_us);
        ++ac_sync_waits;
        if (w < 0) { ++ac_sync_timeouts; w = -1 - w; }
        if (w > 20) ++ac_sync_waited;
        ac_sync_us_total += w;
        if (w > ac_sync_us_max) ac_sync_us_max = w;
    }
    const int before_copy = ac_kicks && async_check_copies() == ac_copies_at_kick;
    if (before_copy) ++ac_read_before_copy;
    ac_pending_lag = before_copy;
    ac_pending_lag_copies = ac_copies_at_kick;
    const uint64_t now = async_check_us();
    async_check_take();
    if (fd != async_check_fd) ++ac_foreign_reads;
    if (ac_queued > 0) __atomic_sub_fetch(&ac_queued, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&ac_active, 1, __ATOMIC_RELEASE);
    ac_kicked = 0;
    const int64_t n = ++ac_reads;
    ac_read_version = ac_version;
    ac_read_us = now;
    ac_read_count_a = async_check_count_a(fd);
    async_check_counts(fd, ac_cnt_start);
    ac_kicks_at_start = ac_kicks;
    if (fd && fd == async_check_building_fd()) ++ac_read_building;
    ac_read_faults0 = tlg_async_watch_read[0] + tlg_async_watch_read[1];
    ac_ctr_faults0 = tlg_async_watch_read[2] + tlg_async_watch_read[3];
    ac_read_slot = ac_kick_slot;
    ac_read_value = ac_kick_value;
    const uint64_t queue = ac_queue_us && now > ac_queue_us ? now - ac_queue_us : 0;
    if (queue > ac_max_queue_us) ac_max_queue_us = queue;
    const int moved = ac_kick_version != ac_version;
    const uint32_t kick_a = ac_kick_count_a, read_a = ac_read_count_a;
    async_check_give();
    if (moved && async_check_log_now())
        printf("Async check: reader starts on tables reset after its kick (t=%.3f s, thread %u, waited %.1f ms in the "
               "queue, table A %u pools at the kick, %u now)\n",
               now / 1e6, host_thread_id(), queue / 1e3, kick_a, read_a);
    if (async_check_delay_ms && n % async_check_every == 0) {
        ++ac_delays;
        host_sleep_ms(async_check_delay_ms);
    }
}
static ABI void async_check_read_end(void) {
    const uint64_t now = async_check_us();
    async_check_take();
    __atomic_sub_fetch(&ac_active, 1, __ATOMIC_RELEASE);
    const uint64_t took = now - ac_read_us;
    if (took > ac_max_read_us) ac_max_read_us = took;
    const int moved = ac_read_version != ac_version;
    if (moved) ++ac_read_moved;
    const uint32_t read_a = ac_read_count_a;
    const int faulted = tlg_async_watch_read[0] + tlg_async_watch_read[1] != ac_read_faults0;
    ac_reads_faulted += faulted;
    const int ctr_faulted = tlg_async_watch_read[2] + tlg_async_watch_read[3] != ac_ctr_faults0;
    const uint32_t count = ac_ctr_addr ? *(volatile uint32_t *)ac_ctr_addr : 0;
    uint32_t bad = 0, first_bad = 0, first_pool = 0;
    const uint64_t fd = async_check_fd, base = tlg_async_watch_lo;
    const uint32_t pools = fd ? async_check_count_a(fd) : 0;
    if (count) {
        ++ac_reads_records;
        ac_reads_records_nofault += !faulted;
        ac_reads_marked_nofault += !faulted && tlg_async_gpu_last == 1;
        if (count > ac_max_count) ac_max_count = count;
        const uint32_t n = count < 0x400 ? count : 0x400;
        ac_records_total += n;
        const uint64_t table = fd ? *(volatile uint64_t *)(fd + 0x31e30) : 0;
        for (uint32_t i = 0; base && table && i < n; ++i) {
            const uint32_t pool = *(volatile uint16_t *)(base + (uint64_t)i * 0x70 + 0x6a);
            if (pool < pools && *(volatile uint64_t *)(table + (uint64_t)pool * 8)) continue;
            if (!bad++) first_bad = i, first_pool = pool;
        }
        if (bad) ++ac_bad_reads, ac_bad_records += bad;
    }
    /* table B results (where the player crashes were): records dev+0x2840 (40 bytes, pool at +0x26),
     * order dev+0x28a8, count dev+0x28b0; table B of this FrameData at +0x31e48 / +0x31e50 */
    uint32_t b_bad = 0, b_max = 0, b_n = 0, b_pools = 0, b_other = 0, b_first = 0;
    if (ac_read_device && fd) {
        uint64_t sz = 0, rec_sz = 0;
        const uint64_t rec = async_check_res(*(volatile uint64_t *)(ac_read_device + 0x2840), &rec_sz);
        const uint64_t ord = async_check_res(*(volatile uint64_t *)(ac_read_device + 0x28a8), &sz);
        const uint64_t cnt = async_check_res(*(volatile uint64_t *)(ac_read_device + 0x28b0), &sz);
        const uint64_t btab = *(volatile uint64_t *)(fd + 0x31e48);
        b_pools = *(volatile uint32_t *)(fd + 0x31e50);
        uint64_t g = 0, f0 = 0, f1 = 0;
        async_guard_peek(&g, (uint64_t)(uintptr_t)(image + 0x59a1b40), 8);
        if (g && async_guard_peek(&f0, g + 0x58, 8) == 8 && async_guard_peek(&f1, g + 0x60, 8) == 8) {
            const uint64_t of = f0 == fd ? f1 : f1 == fd ? f0 : 0;
            if (of) b_other = *(volatile uint32_t *)(of + 0x31e50);
        }
        if (rec && ord && cnt && btab && b_pools) { /* no B pools: the reader skips phase B */
            b_n = *(volatile uint32_t *)cnt;
            if (b_n > 0x1000) b_n = 0x1000;
            if (b_n) ++ac_b_reads;
            for (uint32_t i = 0; i < b_n; ++i) {
                const uint32_t k = *(volatile uint32_t *)(ord + 4ull * i);
                if (40ull * k + 40 > rec_sz) { ++b_bad; continue; }
                const uint32_t pool = *(volatile uint16_t *)(rec + 40ull * k + 0x26);
                if (pool + 1 > b_max) b_max = pool + 1;
                if (pool >= b_pools || !*(volatile uint64_t *)(btab + 8ull * pool)) { if (!b_bad++) b_first = pool; }
            }
            ac_b_records += b_n;
            ac_b_bad += b_bad;
            if (b_n) {
                const int64_t d = (int64_t)b_pools - b_max; /* 0 = newest pool used */
                ++ac_b_hist[d <= 0 ? 0 : d == 1 ? 1 : d == 2 ? 2 : 3];
                if (b_max == b_pools) ++ac_b_newest;
                if (b_other > b_pools) ++ac_b_other_more;
            }
        } else if (b_pools) ++ac_b_nomap;
    }
    const int end_before_copy = ac_kicks && async_check_copies() == ac_copies_at_kick;
    if (end_before_copy) ++ac_end_before_copy;
    if (ac_kicks != ac_kicks_at_start) ++ac_reads_overrun;
    if (fd && fd == async_check_building_fd()) ++ac_read_end_building;
    uint32_t cnt_end[3];
    async_check_counts(fd, cnt_end);
    int grew = 0;
    for (int t = 0; t < 3; ++t) {
        if (ac_cnt_start[t] > ac_cnt_kick[t]) ++ac_cnt_grew_before[t];
        if (cnt_end[t] > ac_cnt_start[t]) ++ac_cnt_grew_during[t], grew = 1;
        if (cnt_end[t] < ac_cnt_start[t] || ac_cnt_start[t] < ac_cnt_kick[t]) ++ac_cnt_shrank[t];
    }
    const uint32_t ck[3] = {ac_cnt_kick[0], ac_cnt_kick[1], ac_cnt_kick[2]};
    const uint32_t cs[3] = {ac_cnt_start[0], ac_cnt_start[1], ac_cnt_start[2]};
    const int cnt_line = (grew || cs[0] != ck[0] || cs[1] != ck[1] || cs[2] != ck[2]) && ac_cnt_lines < 30;
    if (cnt_line) ++ac_cnt_lines;
    const int32_t rslot = ac_read_slot, rvalue = ac_read_value;
    const int64_t nread = ac_reads, nkick = ac_kicks;
    async_check_summary(now, 0);
    async_check_give();
    if (cnt_line)
        printf("Async check: pool lists changed (read %" PRId64 ", t=%.3f s): A %u/%u/%u, B %u/%u/%u, C %u/%u/%u "
               "(kick/start/end), read took %.1f ms, records %u\n", nread, now / 1e6, ck[0], cs[0], cnt_end[0], ck[1],
               cs[1], cnt_end[1], ck[2], cs[2], cnt_end[2], took / 1e3, count);
    if (end_before_copy && ac_lag_lines < 40) {
        ++ac_lag_lines;
        printf("Async check: read %" PRId64 " (t=%.3f s) ran before our GPU thread reached its kick's copy: table B "
               "%u results (%u bad), %u pools, other FrameData %u, largest pool used %u; table A records %u (%u bad)\n",
               nread, now / 1e6, b_n, b_bad, b_pools, b_other, b_max ? b_max - 1 : 0, count, bad);
    }
    if (b_bad && ac_b_lines < 40) {
        ++ac_b_lines;
        printf("Async check: table B read %" PRId64 " (t=%.3f s): %u results, %u with a pool past the end or empty "
               "(first pool %u), table B %u pools, other FrameData %u, largest pool used %u\n", nread, now / 1e6, b_n,
               b_bad, b_first, b_pools, b_other, b_max ? b_max - 1 : 0);
    }
    if (bad && ac_bad_reads <= 40) {
        const unsigned char *r = (const unsigned char *)(base + (uint64_t)first_bad * 0x70);
        printf("Async check: read %" PRId64 " (kick %" PRId64 ", t=%.3f s): count %u, %u records with a pool past the end or "
               "empty (first #%u: pool %u of %u); counter slot %d value %d; faults this read: list %d, count %d; record:",
               nread, nkick, now / 1e6, count, bad, first_bad, first_pool, pools, rslot, rvalue, faulted, ctr_faulted);
        for (int b = 0; b < 0x70; ++b) printf("%s%02x", b % 16 ? "" : " ", r[b]);
        if (first_bad) {
            printf("; record before:");
            for (int b = 0; b < 0x70; ++b) printf("%s%02x", b % 16 ? "" : " ", r[b - 0x70]);
        }
        printf("\n");
    }
    if (moved && async_check_log_now())
        printf("Async check: tables were reset while the reader ran (t=%.3f s, read took %.1f ms, table A %u pools at "
               "the start, %u now)\n",
               now / 1e6, took / 1e3, read_a, async_check_count_a(async_check_fd));
}
/* A hook at a function entry whose first 6 bytes are push rbp; mov rbp,rsp; push r15: the stub
 * calls hook with the entry's argument registers, then runs those 6 bytes and jumps back. */
static const unsigned char async_check_prologue[6] = {0x55, 0x48,0x89,0xe5, 0x41,0x57};
static int async_check_entry(Segment *segments, uint64_t count, uint64_t site, uintptr_t hook) {
    if (!mapped(segments, count, site, 6) || memcmp(image + site, async_check_prologue, 6)) return 0;
    unsigned char *stub = allocate(page_size);
    reinit_stub(stub, hook, (uintptr_t)(stub + 64));
    const uintptr_t back = (uintptr_t)image + site + 6;
    memcpy(stub + 64, async_check_prologue, 6);
    stub[70] = 0xff; stub[71] = 0x25; memset(stub + 72, 0, 4); memcpy(stub + 76, &back, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) return 0;
    protect(stub, page_size, 5);
    const int32_t relative = (int32_t)delta;
    image[site] = 0xe9; memcpy(image + site + 1, &relative, 4);
    image[site + 5] = 0x90;
    return 1;
}
static void install_async_check(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_ASYNC_CHECK");
    async_check_mode = mode ? (int)strtoul(mode, NULL, 0) : 0;
    if (async_check_mode <= 0) return;
    const char *delay = getenv("TLG_ASYNC_CHECK_DELAY"), *every = getenv("TLG_ASYNC_CHECK_EVERY");
    async_check_delay_ms = delay ? (unsigned)strtoul(delay, NULL, 0) : 0;
    if (every && strtoul(every, NULL, 0)) async_check_every = (unsigned)strtoul(every, NULL, 0);
    const char *sync = getenv("TLG_ASYNC_SYNC");
    ac_sync_timeout_us = sync ? (int64_t)strtoul(sync, NULL, 0) : 0;
    static const uint64_t reset = 0xdfdea0, kick = 0xc49540, queue = 0x2558a0, reader = 0xc4c570;
    if (!mapped(segments, count, reader, 6) || memcmp(image + reader, async_check_prologue, 6) ||
        !mapped(segments, count, reset, 6) || memcmp(image + reset, async_check_prologue, 6) ||
        !mapped(segments, count, queue, 6) || memcmp(image + queue, async_check_prologue, 6) ||
        !mapped(segments, count, kick, 6)) {
        printf("Async check: unavailable (code differs)\n");
        return;
    }
    /* the kick: the camera cut hook owns that entry when it is on and calls async_check_kick */
    const int kick_shared = image[kick] == 0xe9;
    if (!kick_shared && !async_check_entry(segments, count, kick, (uintptr_t)async_check_kick)) {
        printf("Async check: unavailable (kick entry differs)\n");
        return;
    }
    /* the reader: wrapped, so the end is seen too.
     * push rdi,rsi,rdx,rcx,r8,r9; sub rsp,8; call start; add rsp,8; pop them; sub rsp,8; call trampoline;
     * add rsp,8; push rax,rdx; sub rsp,8; call end; add rsp,8; pop rdx,rax; ret */
    unsigned char *stub = allocate(page_size), *p = stub;
    static const unsigned char save[] = {0x57, 0x56, 0x52, 0x51, 0x41,0x50, 0x41,0x51, 0x48,0x83,0xec,0x08};
    static const unsigned char load[] = {0x48,0x83,0xc4,0x08, 0x41,0x59, 0x41,0x58, 0x59, 0x5a, 0x5e, 0x5f, 0x48,0x83,0xec,0x08};
    static const unsigned char keep[] = {0x48,0x83,0xc4,0x08, 0x50, 0x52, 0x48,0x83,0xec,0x08};
    static const unsigned char done[] = {0x48,0x83,0xc4,0x08, 0x5a, 0x58, 0xc3};
    unsigned char *const trampoline = stub + 128;
    p = async_guard_emit(p, save, sizeof(save));
    p = async_guard_abs(p, 0xb8, (uintptr_t)async_check_read_start, 0xd0);
    p = async_guard_emit(p, load, sizeof(load));
    p = async_guard_abs(p, 0xb8, (uintptr_t)trampoline, 0xd0);
    p = async_guard_emit(p, keep, sizeof(keep));
    p = async_guard_abs(p, 0xb8, (uintptr_t)async_check_read_end, 0xd0);
    p = async_guard_emit(p, done, sizeof(done));
    if (p > trampoline) fail("async check: stub too large");
    memcpy(trampoline, async_check_prologue, 6);
    async_guard_jmp_abs(trampoline + 6, (uintptr_t)image + reader + 6);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + reader + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Async check: unavailable (outside relative-jump range)\n");
        return;
    }
    if (!async_check_entry(segments, count, reset, (uintptr_t)async_check_reset) ||
        !async_check_entry(segments, count, queue, (uintptr_t)async_check_queue)) {
        printf("Async check: unavailable (hook failed)\n");
        return;
    }
    protect(stub, page_size, 5);
    const int32_t relative = (int32_t)delta;
    image[reader] = 0xe9; memcpy(image + reader + 1, &relative, 4);
    image[reader + 5] = 0x90;
    printf("Async check: ready (%s%s; kick %s)", async_check_mode == 2 ? "fix: a reset waits for its reader" : "log only",
           async_check_delay_ms ? ", TEST: delaying readers" : "", kick_shared ? "via the camera cut hook" : "own hook");
    if (async_check_delay_ms) printf(" delay %u ms every %u reads", async_check_delay_ms, async_check_every);
    printf("\n");
}

/* Camera cut for the AA history (same source as the new engine, api-contract K4): the entry of
 * RenderDev BeginRecording 0xc49540 (rdi device, rsi FrameData, rdx record flag). FrameData +
 * 0x31ea8 is 1 when the culling saw a cut request or a zero game step (+0x31eac is the step, 0.0
 * then), 2 when the targets were re-made. Zero-step frames come in normal play above 30 FPS and
 * the picture does not move then, so only a cut request (flag 1 with a step) or new targets count.
 * TLG_AA_CUT_HOOK=0 leaves the entry alone. */
/* The main camera for FSR / frame generation, as the new engine reads it: the frame's view slots
 * (FrameData + 0x5d0 + 0xa60 * i, count + 0x29dd0, at most 64), the one whose render object
 * (+0x290) has kind 0 (object + 0x40). + 0x1d0 is its projection without the TAA jitter, for row
 * vectors: w = s * z with s = +-1 in [11]; depth = A + B / d with A = s * [10], B = [14]. */
static int frame_camera_wanted; /* TLG_AA_BACKPORT bit 32 */
static void frame_camera_note(uint64_t frame) {
    uint32_t views;
    memcpy(&views, (const void *)(uintptr_t)(frame + 0x29dd0), 4);
    if (views > 64) return;
    for (uint32_t i = 0; i < views; ++i) {
        const uint64_t view = frame + 0x5d0 + 0xa60 * (uint64_t)i;
        uint64_t object;
        memcpy(&object, (const void *)(uintptr_t)(view + 0x290), 8);
        if (!object) continue;
        uint32_t kind;
        memcpy(&kind, (const void *)(uintptr_t)(object + 0x40), 4);
        if (kind != 0) continue;
        float p[16];
        memcpy(p, (const void *)(uintptr_t)(view + 0x1d0), sizeof p);
        const float s = p[11];
        if (fabsf(fabsf(s) - 1.0f) > 1e-3f || fabsf(p[3]) > 1e-4f || fabsf(p[7]) > 1e-4f ||
            fabsf(p[15]) > 1e-4f || p[0] == 0.0f || p[5] == 0.0f) return;
        const double A = (double)s * p[10], B = p[14];
        const double d0 = A != 0.0 ? -B / A : INFINITY, d1 = A != 1.0 ? B / (1.0 - A) : INFINITY;
        if (!(d0 > 0.0) || !(d1 > 0.0)) return;
        const double near_d = d0 < d1 ? d0 : d1, far_d = d0 < d1 ? d1 : d0;
        tlggpu_note_game_camera((float)near_d, isinf(far_d) ? 1.0e7f : (float)far_d,
                                2.0f * atanf(1.0f / fabsf(p[5])));
        return;
    }
}
static ABI void frame_cut_note(uint64_t device, uint64_t frame, uint64_t record) {
    if (async_check_mode > 0) async_check_kick(device, frame, record);
    (void)device, (void)record;
    if (!frame) return;
    uint32_t flag;
    float step;
    memcpy(&flag, (const void *)(uintptr_t)(frame + 0x31ea8), 4);
    memcpy(&step, (const void *)(uintptr_t)(frame + 0x31eac), 4);
    if (flag == 2 || (flag == 1 && step != 0.0f)) tlggpu_note_frame_cut(1);
    if (frame_camera_wanted) frame_camera_note(frame);
}
static void install_frame_cut(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_AA_CUT_HOOK");
    if (mode && !strtoul(mode, NULL, 0)) return;
    static const uint64_t site = 0xc49540;
    const char *bp = getenv("TLG_AA_BACKPORT");
    frame_camera_wanted = !bp || (strtoul(bp, NULL, 0) & 32); /* on by default */
    /* push rbp; mov rbp, rsp; push r15; push r14 */
    static const unsigned char prologue[8] = {0x55, 0x48,0x89,0xe5, 0x41,0x57, 0x41,0x56};
    if (!mapped(segments, count, site, 8) || memcmp(image + site, prologue, 8)) {
        printf("Camera cut hook: unavailable (code differs)\n");
        return;
    }
    unsigned char *stub = allocate(page_size);
    reinit_stub(stub, (uintptr_t)frame_cut_note, (uintptr_t)(stub + 64));
    /* the 6 bytes the jump replaces (push rbp; mov rbp, rsp; push r15), then jmp [rip] back */
    const uintptr_t back = (uintptr_t)image + site + 6;
    memcpy(stub + 64, prologue, 6);
    stub[70] = 0xff; stub[71] = 0x25; memset(stub + 72, 0, 4); memcpy(stub + 76, &back, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Camera cut hook: unavailable (outside relative-jump range)\n");
        return;
    }
    protect(stub, page_size, 5);
    const int32_t relative = (int32_t)delta;
    image[site] = 0xe9; memcpy(image + site + 1, &relative, 4);
    image[site + 5] = 0x90;
    printf("Camera cut hook: ready (AA history resets on the game's camera cuts)\n");
}

static void install_slowmo_step(Segment *segments, uint64_t count) {
    static const uint64_t site = 0xd1665a, back = 0xd16668, scale = 0x14f1818; /* 1/360 */
    /* game_step_raw: vmovss xmm0, [rdi+0x19c]; 6-byte nop */
    static const unsigned char raw[14] = {0xc5,0xfa,0x10,0x87,0x9c,0x01,0x00,0x00, 0x66,0x0f,0x1f,0x44,0x00,0x00};
    if (!mapped(segments, count, site, 14) || memcmp(image + site, raw, 14)) return;
    unsigned char *stub = allocate(page_size), *s = stub;
    const uintptr_t flag = (uintptr_t)&tlg_slowmo_game_step, to_back = (uintptr_t)image + back,
                    to_scale = (uintptr_t)image + scale;
    /* lea rsp,[rsp-128]; push rax; mov rax, &flag; cmp byte [rax], 0; pop rax; lea rsp,[rsp+128] */
    static const unsigned char a[] = {0x48,0x8d,0x64,0x24,0x80, 0x50, 0x48,0xb8};
    memcpy(s, a, sizeof a); s += sizeof a; memcpy(s, &flag, 8); s += 8;
    static const unsigned char b[] = {0x80,0x38,0x00, 0x58, 0x48,0x8d,0xa4,0x24,0x80,0x00,0x00,0x00};
    memcpy(s, b, sizeof b); s += sizeof b;
    *s++ = 0x75; *s++ = 8 + 14;                                     /* jne rounded */
    memcpy(s, raw, 8); s += 8;                                      /* vmovss xmm0, [rdi+0x19c] */
    *s++ = 0xff; *s++ = 0x25; memset(s, 0, 4); s += 4; memcpy(s, &to_back, 8); s += 8;
    /* rounded: vroundss xmm0,xmm0,xmm0,9; lea rsp,[rsp-128]; push rax; mov rax, &scale;
     * vmulss xmm0,xmm0,[rax]; pop rax; lea rsp,[rsp+128]; jmp back */
    static const unsigned char c[] = {0xc4,0xe3,0x79,0x0a,0xc0,0x09, 0x48,0x8d,0x64,0x24,0x80, 0x50, 0x48,0xb8};
    memcpy(s, c, sizeof c); s += sizeof c; memcpy(s, &to_scale, 8); s += 8;
    static const unsigned char d[] = {0xc5,0xfa,0x59,0x00, 0x58, 0x48,0x8d,0xa4,0x24,0x80,0x00,0x00,0x00};
    memcpy(s, d, sizeof d); s += sizeof d;
    *s++ = 0xff; *s++ = 0x25; memset(s, 0, 4); s += 4; memcpy(s, &to_back, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Slow-motion step: unavailable (outside relative-jump range)\n");
        return;
    }
    protect(stub, page_size, 5);
    const int32_t relative = (int32_t)delta;
    image[site] = 0xe9; memcpy(image + site + 1, &relative, 4);
    memset(image + site + 5, 0x90, 9);
    printf("Slow-motion step: ready (game's own step while the slow-motion cap runs)\n");
}

/* Direct mouse camera (issue #136; TLG_MOUSE_DIRECT=0 turns it off, the mouse then moves the right
 * stick). Through the stick the mouse got the game's stick feel: an ease-in, a speed cap and a spin
 * that carries on after the stick is let go (the turn speed is kept in cam+0x2530/0x2534 and halved
 * every frame on the idle path). Here mouse counts become a turn angle that goes straight into the
 * game's own turn step, so the pitch limits still apply:
 *   gate    0x6a58b1  input stage: with mouse motion waiting, also run the camera lock checks
 *                     (0x6a58cf) when the stick is idle;
 *   idle    0x6a5980  no input or a locked camera: closed, and waiting motion is dropped;
 *   open    0x6a5fae  the lock checks passed: open;
 *   route   0x70617e  turn step: take the waiting motion (mouse_cam_take); with some, run the turn
 *                     code (0x7061fb) also when the stick is idle;
 *   pitch   0x70625f  add this pass's pitch to the frame's pitch step (xmm3);
 *   yaw     0x706272  add this pass's yaw to the frame's yaw step (xmm5); the flags of the compare
 *                     before it are still in use, so the stub leaves them alone;
 *   spin    0x706943  after the turn speed is stored: zero it when the mouse turned this pass.
 * Gate and idle both count camera passes; runtime_pad.c drops mouse motion while they stop
 * (menus, other camera modes), so no turn piles up for later. */
extern volatile unsigned char tlg_mouse_cam_ready, tlg_mouse_cam_open;
extern volatile uint64_t tlg_mouse_cam_passes, tlg_mouse_cam_pending;
static float mouse_cam_step[2]; /* this pass: pitch, yaw (radians) */
static unsigned char mouse_cam_turned;

static ABI int mouse_cam_take(void) {
    float f[2] = {0.0f, 0.0f};
    if (tlg_mouse_cam_open) {
        const uint64_t v = __atomic_exchange_n(&tlg_mouse_cam_pending, 0, __ATOMIC_ACQ_REL);
        memcpy(f, &v, sizeof f);
        for (int i = 0; i < 2; ++i) f[i] = f[i] > 1.0f ? 1.0f : f[i] < -1.0f ? -1.0f : f[i];
    }
    mouse_cam_step[0] = f[0]; mouse_cam_step[1] = f[1];
    mouse_cam_turned = f[0] != 0.0f || f[1] != 0.0f;
    return mouse_cam_turned;
}

static unsigned char *put(unsigned char *s, const void *bytes, size_t n) { memcpy(s, bytes, n); return s + n; }
static unsigned char *put_rax(unsigned char *s, uintptr_t value) { /* movabs rax, value */
    *s++ = 0x48; *s++ = 0xb8; memcpy(s, &value, 8); return s + 8;
}
static unsigned char *put_jump(unsigned char *s, uintptr_t to) { /* jmp [rip]; dq to */
    *s++ = 0xff; *s++ = 0x25; memset(s, 0, 4); s += 4; memcpy(s, &to, 8); return s + 8;
}

static void install_mouse_camera(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_MOUSE_DIRECT");
    if (mode && !strtoul(mode, NULL, 0)) { printf("Mouse camera: right stick (TLG_MOUSE_DIRECT=0)\n"); return; }
    enum { GATE, IDLE, OPEN, ROUTE, PITCH, YAW, SPIN, SITES };
    static const struct { uint64_t at; unsigned char n, code[11]; } site[SITES] = {
        {0x6a58b1, 8, {0xc5,0xfa,0x10,0x80,0x74,0x01,0x00,0x00}},                     /* vmovss xmm0,[rax+0x174] */
        {0x6a5980, 11, {0x49,0xc7,0x87,0x90,0x24,0x00,0x00,0x00,0x00,0x00,0x00}},    /* mov qword [r15+0x2490],0 */
        {0x6a5fae, 9, {0xc4,0xc1,0x7a,0x11,0x8f,0x94,0x24,0x00,0x00}},              /* vmovss [r15+0x2494],xmm1 */
        {0x70617e, 9, {0xc4,0xc1,0x7a,0x10,0x87,0x90,0x24,0x00,0x00}},              /* vmovss xmm0,[r15+0x2490] */
        {0x70625f, 5, {0xc5,0xfa,0x59,0x5a,0x0c}},                                  /* vmulss xmm3,xmm0,[rdx+0xc] */
        {0x706272, 9, {0xc4,0xc1,0x72,0x59,0xaf,0x94,0x24,0x00,0x00}},              /* vmulss xmm5,xmm1,[r15+0x2494] */
        {0x706943, 9, {0xc4,0xc1,0x7a,0x11,0x97,0x34,0x25,0x00,0x00}}};             /* vmovss [r15+0x2534],xmm2 */
    static const uint64_t lock_checks = 0x6a58cf, turn = 0x7061fb;
    static const unsigned char turn_code[2] = {0xa8, 0x02}; /* test al, 2 */
    for (int i = 0; i < SITES; ++i)
        if (!mapped(segments, count, site[i].at, site[i].n) || memcmp(image + site[i].at, site[i].code, site[i].n)) goto mismatch;
    if (!mapped(segments, count, turn, 2) || memcmp(image + turn, turn_code, 2) || !mapped(segments, count, lock_checks, 1))
        goto mismatch;

    static const unsigned char red_in[] = {0x48,0x8d,0x64,0x24,0x80}, red_out[] = {0x48,0x8d,0xa4,0x24,0x80,0x00,0x00,0x00};
    static const unsigned char count_pass[] = {0x51, 0x48,0x8b,0x08, 0x48,0x8d,0x49,0x01, 0x48,0x89,0x08, 0x59}; /* push rcx; ++[rax] without flags; pop rcx */
    const uintptr_t pending = (uintptr_t)&tlg_mouse_cam_pending, open = (uintptr_t)&tlg_mouse_cam_open,
                    passes = (uintptr_t)&tlg_mouse_cam_passes;
    unsigned char *stub = allocate(page_size), *s = stub, *entry[SITES];
#define BACK(i) ((uintptr_t)image + site[i].at + site[i].n)

    /* gate: replay; pending != 0 -> lock checks, else back */
    entry[GATE] = s; s = put(s, site[GATE].code, site[GATE].n);
    s = put(s, red_in, sizeof red_in); *s++ = 0x50; s = put_rax(s, pending);
    { static const unsigned char b[] = {0x48,0x83,0x38,0x00, 0x58}; s = put(s, b, sizeof b); } /* cmp qword [rax],0; pop rax */
    s = put(s, red_out, sizeof red_out);
    *s++ = 0x75; *s++ = 14;                                                       /* jne lock checks */
    s = put_jump(s, BACK(GATE)); s = put_jump(s, (uintptr_t)image + lock_checks);

    /* idle: replay; open = 0; pending = 0; ++passes */
    entry[IDLE] = s; s = put(s, site[IDLE].code, site[IDLE].n);
    s = put(s, red_in, sizeof red_in); *s++ = 0x50;
    s = put_rax(s, open); *s++ = 0xc6; *s++ = 0x00; *s++ = 0x00;                  /* mov byte [rax],0 */
    s = put_rax(s, pending);
    { static const unsigned char b[] = {0x48,0xc7,0x00,0x00,0x00,0x00,0x00}; s = put(s, b, sizeof b); } /* mov qword [rax],0 */
    s = put_rax(s, passes); s = put(s, count_pass, sizeof count_pass);
    *s++ = 0x58; s = put(s, red_out, sizeof red_out); s = put_jump(s, BACK(IDLE));

    /* open: replay; open = 1; ++passes */
    entry[OPEN] = s; s = put(s, site[OPEN].code, site[OPEN].n);
    s = put(s, red_in, sizeof red_in); *s++ = 0x50;
    s = put_rax(s, open); *s++ = 0xc6; *s++ = 0x00; *s++ = 0x01;                  /* mov byte [rax],1 */
    s = put_rax(s, passes); s = put(s, count_pass, sizeof count_pass);
    *s++ = 0x58; s = put(s, red_out, sizeof red_out); s = put_jump(s, BACK(OPEN));

    /* route: replay; eax = mouse_cam_take() with everything else kept (rax is not live here: both
     * ways on set eax from [r15+0x2444] first); turned -> eax = [r15+0x2444], turn code */
    entry[ROUTE] = s; s = put(s, site[ROUTE].code, site[ROUTE].n);
    s = put(s, red_in, sizeof red_in);
    { static const unsigned char b[] = {0x55, 0x48,0x89,0xe5, 0x48,0x83,0xe4,0xf0,       /* push rbp; mov rbp,rsp; and rsp,-16 */
          0x51,0x52,0x56,0x57,0x41,0x50,0x41,0x51,0x41,0x52,0x41,0x53,                  /* push rcx rdx rsi rdi r8-r11 */
          0x48,0x8d,0xa4,0x24,0x00,0xff,0xff,0xff};                                    /* lea rsp,[rsp-0x100] */
      s = put(s, b, sizeof b); }
    for (int r = 0; r < 16; r++) {                                                /* movups [rsp+r*16], xmmR */
        if (r >= 8) *s++ = 0x44;
        *s++ = 0x0f; *s++ = 0x11; *s++ = (unsigned char)(0x84 | ((r & 7) << 3)); *s++ = 0x24;
        const int32_t off = r * 16; memcpy(s, &off, 4); s += 4;
    }
    s = put_rax(s, (uintptr_t)mouse_cam_take); *s++ = 0xff; *s++ = 0xd0;          /* call rax */
    for (int r = 0; r < 16; r++) {                                                /* movups xmmR, [rsp+r*16] */
        if (r >= 8) *s++ = 0x44;
        *s++ = 0x0f; *s++ = 0x10; *s++ = (unsigned char)(0x84 | ((r & 7) << 3)); *s++ = 0x24;
        const int32_t off = r * 16; memcpy(s, &off, 4); s += 4;
    }
    { static const unsigned char b[] = {0x48,0x8d,0xa4,0x24,0x00,0x01,0x00,0x00,        /* lea rsp,[rsp+0x100] */
          0x41,0x5b,0x41,0x5a,0x41,0x59,0x41,0x58,0x5f,0x5e,0x5a,0x59,                  /* pop r11-r8 rdi rsi rdx rcx */
          0x48,0x89,0xec, 0x5d};                                                       /* mov rsp,rbp; pop rbp */
      s = put(s, b, sizeof b); }
    s = put(s, red_out, sizeof red_out);
    { static const unsigned char b[] = {0x85,0xc0, 0x74,7 + 14,                         /* test eax,eax; jz back */
          0x41,0x8b,0x87,0x44,0x24,0x00,0x00};                                         /* mov eax,[r15+0x2444] */
      s = put(s, b, sizeof b); }
    s = put_jump(s, (uintptr_t)image + turn); s = put_jump(s, BACK(ROUTE));

    /* pitch / yaw: replay; add this pass's step (vaddss leaves the flags alone) */
    for (int k = 0; k < 2; ++k) {
        const int i = k ? YAW : PITCH;
        entry[i] = s; s = put(s, site[i].code, site[i].n);
        s = put(s, red_in, sizeof red_in); *s++ = 0x50; s = put_rax(s, (uintptr_t)&mouse_cam_step[k]);
        *s++ = 0xc5; *s++ = k ? 0xd2 : 0xe2; *s++ = 0x58; *s++ = k ? 0x28 : 0x18;    /* vaddss xmm5/xmm3, same, [rax] */
        *s++ = 0x58; s = put(s, red_out, sizeof red_out); s = put_jump(s, BACK(i));
    }

    /* spin: replay; turned -> zero the stored turn speed (pitch, yaw) */
    entry[SPIN] = s; s = put(s, site[SPIN].code, site[SPIN].n);
    s = put(s, red_in, sizeof red_in); *s++ = 0x50; s = put_rax(s, (uintptr_t)&mouse_cam_turned);
    { static const unsigned char b[] = {0x80,0x38,0x00, 0x74,22,                        /* cmp byte [rax],0; je done */
          0x41,0xc7,0x87,0x30,0x25,0x00,0x00,0x00,0x00,0x00,0x00,                      /* mov dword [r15+0x2530],0 */
          0x41,0xc7,0x87,0x34,0x25,0x00,0x00,0x00,0x00,0x00,0x00,                      /* mov dword [r15+0x2534],0 */
          0x58};                                                                       /* done: pop rax */
      s = put(s, b, sizeof b); }
    s = put(s, red_out, sizeof red_out); s = put_jump(s, BACK(SPIN));
#undef BACK

    int32_t relative[SITES];
    for (int i = 0; i < SITES; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)entry[i] - (int64_t)(uintptr_t)(image + site[i].at + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Mouse camera: unavailable (outside relative-jump range), right stick\n");
            return;
        }
        relative[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    for (int i = 0; i < SITES; ++i) {
        image[site[i].at] = 0xe9; memcpy(image + site[i].at + 1, &relative[i], 4);
        memset(image + site[i].at + 5, 0x90, site[i].n - 5u);
    }
    tlg_mouse_cam_ready = 1;
    printf("Mouse camera: ready (mouse counts turn the camera directly)\n");
    return;
mismatch:
    printf("Mouse camera: unavailable (code signature mismatch), right stick\n");
}

/* PC Settings door: a "PC Settings" row in the game's own Options list (title screen and pause
 * menu) that opens the settings overlay. The row is a part of the game's menu manager
 * (OptionMenu_ITEM_PC2 title, _PC pause, _PC3 pause without Treasure: entries added to
 * gamemenusetting.lua by tlg_lua.cpp, the unused Exit Game model); its text is drawn by the overlay.
 * Five hooks in the game's menu code (update 1.03 offsets, each checked; the fifth, "cursor", below):
 * - list: after the Options update picked its item list ([rbp-8C0h], count [rbp-8C4h]), it gets a
 *   copy with the PC row before Back, once the manager has made the row's part;
 * - helper: the list helper's start (its items in rsi): whether a list with the row is on screen;
 * - choice: the helper's chosen item (eax) before the item's callback: the PC row hides the list
 *   (as the game's pages do) and opens the overlay instead;
 * - request: the part request function (manager rdi, part rsi, request r12d): drops the cursor's
 *   show while the overlay is open over the list, shows the list again after it closes, and drops
 *   "reqCancel" for the PC row (its part never reports the cancel done: leaving the list would wait
 *   forever); from that cancel on the list is the game's own until its title shows again.
 * TLG_PC_DOOR=0 turns it off. */
extern void tlg_door_open(int title);                  /* tlg_overlay.cpp */

enum { DOOR_LIST, DOOR_HELPER, DOOR_CHOICE, DOOR_REQUEST, DOOR_CURSOR, DOOR_PQ_FILL, DOOR_PQ_INPUT, DOOR_PQ_ASK,
       DOOR_TQ_COUNT, DOOR_TQ_FILL, DOOR_TQ_INPUT, DOOR_TQ_ASK, DOOR_TQ_SOUND, DOOR_TQ_BACK, DOOR_SLOTS };
enum { DS_PC_TITLE, DS_PC_PAUSE, DS_PC_PAUSE3, DS_TITLE, DS_TITLE2, DS_CURSOR, DS_CANCEL, DS_COUNT };
static const uint64_t door_list_site = 0x92756c, door_helper_site = 0x93e621, door_choice_site = 0x93e8ef,
                      door_choice_done = 0x93e94b, door_send_request = 0x93dc50, door_req_site = 0x93dc61,
                      door_req_epilogue = 0x93ddbb, door_sym_hash = 0xe45080, door_sym_intern = 0xe45240,
                      door_req_show = 0x588742c, door_req_hide = 0x588743c, door_req_select = 0x5887440,
                      door_title_list = 0x5887460, door_pause_list = 0x5887480, door_pause_list_t = 0x58874a0;
typedef ABI uint64_t (*DoorHash)(const char *);
typedef ABI uint32_t (*DoorIntern)(const char *, uint64_t, uint64_t, uint64_t);
typedef ABI void (*DoorSend)(uint64_t, uint64_t, uint64_t);

static uintptr_t door_tail[DOOR_SLOTS];               /* each stub's replay of the moved instruction */
static uint32_t door_syms[DS_COUNT];
static int door_syms_ready;
static uint32_t door_copy[3][16];              /* the lists with the row: title, pause+Treasure, pause */
static uint32_t door_items[16], door_count;    /* the list shown last */
static uint32_t door_title_count;               /* entries in door_copy[0] */
static uint64_t door_title_mgr;                 /* the manager of the title screen's Options list */
static int door_title, door_extending, door_leaving;
static uint32_t door_hide_pc;
static float door_row;                          /* the row's place in 1080p pixels (y of its middle) */
static uint64_t door_last_pick, door_cursor_seen, door_list_seen;
static int door_from_list, door_show_pending;   /* atomics: the overlay thread closes */
static _Thread_local int door_own;              /* our own requests pass unfiltered */

static uint32_t door_global(uint64_t offset) { return *(volatile uint32_t *)(image + offset); }
static uint32_t door_intern(const char *name) {
    const uint64_t hash = ((DoorHash)(image + door_sym_hash))(name);
    return ((DoorIntern)(image + door_sym_intern))(name, hash & 0xffffffffu, strlen(name), 0);
}
static void door_symbols(void) {
    if (door_syms_ready) return;
    static const char *const names[DS_COUNT] = {"OptionMenu_ITEM_PC2", "OptionMenu_ITEM_PC", "OptionMenu_ITEM_PC3",
        "OptionMenu_TITLE", "OptionMenu_TITLE2", "OptionMenu_ITEM_CURSOR", "reqCancel"};
    for (int i = 0; i < DS_COUNT; i++) door_syms[i] = door_intern(names[i]);
    door_syms_ready = 1;
}
static int door_is_pc(uint32_t sym) {
    return sym && (sym == door_syms[DS_PC_TITLE] || sym == door_syms[DS_PC_PAUSE] || sym == door_syms[DS_PC_PAUSE3]);
}
static void door_send(uint64_t mgr, uint32_t part, uint32_t request) {
    if (!mgr || !part || !request) return;
    door_own = 1;
    ((DoorSend)(image + door_send_request))(mgr, part, request);
    door_own = 0;
}
/* The manager's part table: [mgr+148h], [mgr+150h] entries of 48 bytes, the part at +8, its key at +28h. */
static int door_has_part(uint64_t mgr, uint32_t key) {
    if (!mgr || !key) return 0;
    const uint64_t parts = *(uint64_t *)(uintptr_t)(mgr + 0x148);
    const uint32_t n = *(uint32_t *)(uintptr_t)(mgr + 0x150);
    for (uint32_t i = 0; i < n && n < 4096; i++) {
        const uint64_t part = *(uint64_t *)(uintptr_t)(parts + i * 48ull + 8);
        if (part && *(uint32_t *)(uintptr_t)(part + 0x28) == key) return 1;
    }
    return 0;
}

static ABI uintptr_t door_list(uint64_t list_var, uint64_t count_var, uint64_t mgr) {
    const uint64_t list = *(uint64_t *)(uintptr_t)list_var;
    const uint32_t count = *(uint32_t *)(uintptr_t)count_var;
    const uint64_t base = (uint64_t)(uintptr_t)image;
    const int which = list == base + door_title_list ? 0 : list == base + door_pause_list_t ? 1
                    : list == base + door_pause_list ? 2 : -1;
    if (which < 0 || count < 2 || count > 15) return door_tail[DOOR_LIST];
    door_symbols();
    const uint64_t now = host_ticks_ms();
    if (now - door_last_pick > 500) door_leaving = 0;   /* the Options update started again */
    door_last_pick = now;
    if (door_leaving) {
        const uint32_t hide = door_hide_pc;
        door_hide_pc = 0;
        if (hide) door_send(mgr, hide, door_global(door_req_hide));
        return door_tail[DOOR_LIST];
    }
    /* Pause rows: Treasure's 638 (no Treasure) or the free one at 685 above Back; title: half way
     * between Copyright (613) and Back (707). */
    static const int pc_sym[3] = {DS_PC_TITLE, DS_PC_PAUSE, DS_PC_PAUSE3};
    static const float row[3] = {660.0f, 685.0f, 638.0f};
    const uint32_t pc = door_syms[pc_sym[which]];
    if (!door_has_part(mgr, pc)) {          /* the manager makes the Options parts a frame later */
        door_extending = 0;
        return door_tail[DOOR_LIST];
    }
    const uint32_t *items = (const uint32_t *)(uintptr_t)list;
    uint32_t *copy = door_copy[which];
    memcpy(copy, items, (count - 1) * 4ull);
    copy[count - 1] = pc;
    copy[count] = items[count - 1];
    memcpy(door_items, copy, (count + 1) * 4ull);
    door_count = count + 1;
    door_title = which == 0;
    if (door_title) { door_title_count = count + 1; door_title_mgr = mgr; }
    door_row = row[which];
    *(uint64_t *)(uintptr_t)list_var = (uint64_t)(uintptr_t)copy;
    *(uint32_t *)(uintptr_t)count_var = count + 1;
    if (!door_extending) {
        door_extending = 1;
        door_send(mgr, pc, door_global(door_req_show));
        door_send(mgr, pc, door_global(door_req_select));
    }
    return door_tail[DOOR_LIST];
}

static ABI uintptr_t door_helper(uint64_t ctx, uint64_t items, uint32_t count, uint64_t cursor) {
    (void)ctx; (void)count; (void)cursor;
    for (int i = 0; i < 3; i++)
        if (items == (uint64_t)(uintptr_t)door_copy[i]) door_list_seen = host_ticks_ms();
    return door_tail[DOOR_HELPER];
}

static ABI uintptr_t door_choice(uint64_t ctx, uint32_t sym, uint64_t rbp, uint64_t cursor) {
    if (!door_syms_ready || !door_is_pc(sym)) return door_tail[DOOR_CHOICE];
    *(uint64_t *)(uintptr_t)(rbp - 0x58) = cursor;     /* what the skipped code stores for the rest */
    const uint64_t mgr = *(uint64_t *)(uintptr_t)*(uint64_t *)(uintptr_t)(ctx + 0x18);
    const uint32_t hide = door_global(door_req_hide);
    door_send(mgr, door_syms[door_title ? DS_TITLE2 : DS_TITLE], hide);
    for (uint32_t i = 0; i < door_count; i++) door_send(mgr, door_items[i], hide);
    door_send(mgr, door_syms[DS_CURSOR], hide);
    __atomic_store_n(&door_show_pending, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&door_from_list, 1, __ATOMIC_RELEASE);
    printf("PC Settings: chosen in the %s Options list\n", door_title ? "title screen's" : "pause menu's");
    tlg_door_open(door_title);
    return (uintptr_t)image + door_choice_done;
}

static ABI uintptr_t door_request(uint64_t mgr, uint32_t part, uint32_t request) {
    if (door_own || !door_syms_ready) return door_tail[DOOR_REQUEST];
    const uint32_t show = door_global(door_req_show);
    const int cancel = request == door_syms[DS_CANCEL];
    if (cancel && door_extending && !door_leaving)
        for (uint32_t i = 0; i < door_count; i++)
            if (door_items[i] == part) {           /* the list is being left: the game's own again */
                door_leaving = 1;
                door_extending = 0;
                for (uint32_t k = 0; k < door_count; k++)
                    if (door_is_pc(door_items[k])) door_hide_pc = door_items[k];
                break;
            }
    if (request == show && (part == door_syms[DS_TITLE] || part == door_syms[DS_TITLE2])) door_leaving = 0;
    if (cancel && door_is_pc(part)) return (uintptr_t)image + door_req_epilogue;
    if (__atomic_exchange_n(&door_show_pending, 0, __ATOMIC_ACQ_REL)) {
        door_send(mgr, door_syms[door_title ? DS_TITLE2 : DS_TITLE], show);
        const uint32_t select = door_global(door_req_select);
        for (uint32_t i = 0; i < door_count; i++) door_send(mgr, door_items[i], select);
        return door_tail[DOOR_REQUEST];
    }
    if (part == door_syms[DS_CURSOR] && request == show) {
        if (__atomic_load_n(&door_from_list, __ATOMIC_ACQUIRE)) return (uintptr_t)image + door_req_epilogue;
        door_cursor_seen = host_ticks_ms();
    }
    return door_tail[DOOR_REQUEST];
}

/* cursor: the end of the game's place function for a list row's cursor (0x922f40: out rdi, the row's
 * part-table entry rsi; the list helper then moves the cursor left by the row picture's width). The
 * title row is a centred picture, so its cursor would sit mid-screen: it gets the left edge of the
 * row above (Copyright) and the height half way between that row and the one below (Back). */
static const uint64_t door_place = 0x922f40, door_place_end = 0x9230f9, door_box = 0xd1d340,
                      door_box_arg = 0x59ae2d8, door_width_k = 0x14efb48, door_width_c = 0x14efb44;
typedef ABI void (*DoorPlace)(float *, uint64_t);
typedef ABI uint64_t (*DoorBox)(uint64_t, uint64_t, uint64_t);
static uint64_t door_entry(uint64_t mgr, uint32_t key) {
    const uint64_t parts = *(uint64_t *)(uintptr_t)(mgr + 0x148);
    const uint32_t n = *(uint32_t *)(uintptr_t)(mgr + 0x150);
    for (uint32_t i = 0; i < n && n < 4096; i++) {
        const uint64_t part = *(uint64_t *)(uintptr_t)(parts + i * 48ull + 8);
        if (part && *(uint32_t *)(uintptr_t)(part + 0x28) == key) return parts + i * 48ull;
    }
    return 0;
}
/* What the list helper takes off a row's x for the cursor (its picture's width, scaled). */
static float door_cursor_shift(uint64_t entry) {
    const float c = *(const float *)(image + door_width_c);
    const uint64_t model = *(uint64_t *)(uintptr_t)(entry + 0x20);
    if (!model) return c;
    const uint64_t box = ((DoorBox)(image + door_box))(model, *(uint64_t *)(image + door_box_arg), 0);
    if (!box) return c;
    return (*(float *)(uintptr_t)(box + 0x160) - *(float *)(uintptr_t)(box + 0x150)) *
           *(const float *)(image + door_width_k) + c;
}
/* Exit row (issue #164, asked for by @TruePCgamer): an "Exit game" row under Back in the game's own
 * pause menu, drawn by the game itself: the part PauseMenu_EXITGAME (the disc's own SYS_EXITGAME
 * picture, in the player's language) and its question PauseMenu_EXITGAME_Q (SYS_QS_EXITGAME), both
 * added to gamemenusetting.lua by tlg_lua.cpp. The disc's two models have no animation graph, so
 * the launcher makes copies that have one (launcher/menu_rows.py); without it a row never shows. The page's code (update 1.03, 0x942fa0) keeps its rows
 * in a table of 4 part keys (0x5887a30, the guard right behind it) and its cursor in [menu+184h]:
 * - rows: the table is copied to a near page with a fifth key; the 6 places that read it point
 *   there, the 2 loops that send the rows their requests count 5 (the 2 that wait until every
 *   row is done keep the game's 4);
 * - fill: the table's last store (0x943329, once): the copy and our keys;
 * - input (0x94527c, the load of the pad's pressed flags [rax+0E7Ch]: up 10h, down 20h, decide
 *   20000h, cancel 40000h): up/down wrap over 5 rows here (the game's "and 3" would skip ours);
 *   decide on our row borrows the game's Return to title ask (cursor 1): its question table
 *   (0x16db770, one key pointer per ask, copied near like the rows) gets our question while it is
 *   open, so the game opens, draws and closes it as its own; back on the list the cursor is ours again;
 * - ask (0x944ef7, the ask's load of the same flags): Yes on our ask quits like the quit key
 *   (TlgQuit::Request) instead of returning to the title.
 * TLG_PAUSE_QUIT=0 turns it off. */
extern void tlg_pause_quit_request(void);              /* tlg_lua.cpp */
static const uint64_t pq_rows = 0x5887a30, pq_fill_site = 0x943329, pq_input_site = 0x94527c,
                      pq_ask_site = 0x944ef7, pq_asks = 0x16db770, pq_symbols = 0x1716240,
                      pq_sound = 0x9224a0, pq_snd_cursor = 0x157a35b, pq_snd_decide = 0x157a30d;
static const uint64_t pq_row_sites[6] = {0x943778, 0x944330, 0x945365, 0x9456d0, 0x94713e, 0x947324};
static const uint64_t pq_ask_sites[6] = {0x944008, 0x945938, 0x945c9a, 0x945e13, 0x9470c5, 0x9476c7};
static const struct { uint64_t at; unsigned char reg, from; } pq_loops[4] = {
    {0x944537, 0xfe, 4}, {0x9458d0, 0xff, 4}, {0x94712b, 0xfe, 3}, {0x947311, 0xfe, 3}};  /* cmp r14/r15, n */
enum { PQ_UP = 0x10, PQ_DOWN = 0x20, PQ_DECIDE = 0x20000, PQ_CANCEL = 0x40000, PQ_ROWS = 5, PQ_EXIT = 4,
       PQ_TITLE = 1 /* Return to title: its ask is borrowed */ };
typedef ABI void (*PqSound)(const char *);
static uint32_t *pq_keys;                               /* near: the 5 row keys */
static uint64_t *pq_ask_q;                              /* near: the 3 asks' question key pointers */
static uint32_t *pq_exit_q;                             /* near: our question's key */
static uint64_t pq_title_q;                             /* the game's pointer for the Return to title ask */
static int pq_asking;                                   /* game thread: our ask is open */
static uint64_t pq_ask_seen;

static void pq_play(uint64_t sound) { ((PqSound)(image + pq_sound))((const char *)(image + sound)); }
static uint32_t pq_intern(const char *name) {           /* with a reference of ours: the game drops its own */
    const uint32_t key = door_intern(name);
    if (key) __atomic_add_fetch((int32_t *)(image + pq_symbols + key * 32ull), 1, __ATOMIC_ACQ_REL);
    return key;
}
static ABI uintptr_t pq_fill(uint32_t back) {
    const uint32_t *game = (const uint32_t *)(image + pq_rows);
    memcpy(pq_keys, game, 3 * 4);
    pq_keys[3] = back;                                  /* the store this hook replaces */
    ((uint32_t *)(image + pq_rows))[3] = back;          /* and the game's own table, for its other readers */
    *pq_exit_q = pq_intern("PauseMenu_EXITGAME_Q");
    pq_keys[PQ_EXIT] = pq_intern("PauseMenu_EXITGAME");
    printf("Exit row: pause menu keys %u %u %u %u + %u (question %u)\n", pq_keys[0], pq_keys[1], pq_keys[2],
           pq_keys[3], pq_keys[PQ_EXIT], *pq_exit_q);
    return door_tail[DOOR_PQ_FILL];
}
/* Whether the page made our row's part (its layout comes from the launcher, launcher/menu_rows.py):
 * [rbp-50h] holds the page's part list (+10h entries of 48 bytes, the part at +8, its key at +28h;
 * +18h count). Without it the cursor keeps to the game's 4 rows. */
static int pq_exit_ready(uint64_t parts) {
    static int said = -1;
    const uint64_t list = parts ? *(uint64_t *)(uintptr_t)parts : 0;
    const uint32_t count = list ? *(uint32_t *)(uintptr_t)(list + 0x18) : 0;
    const uint64_t entries = list ? *(uint64_t *)(uintptr_t)(list + 0x10) : 0;
    int ready = 0;
    for (uint32_t i = 0; entries && i < count && count < 4096 && !ready; i++) {
        const uint64_t part = *(uint64_t *)(uintptr_t)(entries + i * 48ull + 8);
        ready = part && *(uint32_t *)(uintptr_t)(part + 0x28) == pq_keys[PQ_EXIT];
    }
    if (ready != said) {
        said = ready;
        printf(ready ? "Exit row: shown in the pause menu\n"
                     : "Exit row: its part is missing (no layout from the launcher?), 4 rows\n");
    }
    return ready;
}
static ABI uintptr_t pq_input(uint64_t pad, uint64_t menu, uint64_t parts) {
    if (!pad || !menu || !pq_keys[PQ_EXIT]) return door_tail[DOOR_PQ_INPUT];
    const int rows = pq_exit_ready(parts) ? PQ_ROWS : PQ_ROWS - 1;
    volatile uint32_t *flags = (volatile uint32_t *)(uintptr_t)(pad + 0xe7c);
    int32_t *cursor = (int32_t *)(uintptr_t)(menu + 0x184);
    if (*cursor >= rows) *cursor = rows - 1;
    if (pq_asking) {                                    /* the ask closed (No or cancel): our row again */
        pq_asking = 0;
        pq_ask_q[2] = pq_title_q;
        if (host_ticks_ms() - pq_ask_seen < 1000) *cursor = PQ_EXIT;
    }
    uint32_t f = *flags;
    if (f & PQ_UP) { *cursor = (*cursor + rows - 1) % rows; pq_play(pq_snd_cursor); }
    if (f & PQ_DOWN) { *cursor = (*cursor + 1) % rows; pq_play(pq_snd_cursor); }
    f &= ~(uint32_t)(PQ_UP | PQ_DOWN);
    *flags = f;
    if (*cursor == PQ_EXIT && (f & PQ_DECIDE) && !(f & PQ_CANCEL) && !*(volatile uint8_t *)(uintptr_t)(menu + 0x214)) {
        pq_ask_q[2] = (uint64_t)(uintptr_t)pq_exit_q;   /* the game's decide below opens the ask with our question */
        pq_asking = 1;
        pq_ask_seen = host_ticks_ms();
        *cursor = PQ_TITLE;
    }
    return door_tail[DOOR_PQ_INPUT];
}
static ABI uintptr_t pq_ask(uint64_t pad, uint64_t menu) {
    if (!pq_asking || !pad || !menu) return door_tail[DOOR_PQ_ASK];
    pq_ask_seen = host_ticks_ms();
    volatile uint32_t *flags = (volatile uint32_t *)(uintptr_t)(pad + 0xe7c);
    const uint32_t f = *flags;
    if ((f & PQ_DECIDE) && !(f & PQ_CANCEL) && *(int32_t *)(uintptr_t)(menu + 0x184) == 0) {  /* Yes */
        *flags = f & ~(uint32_t)PQ_DECIDE;              /* not the title: the ask stays until the game ends */
        pq_play(pq_snd_decide);
        printf("Exit row: Yes, quitting\n");
        tlg_pause_quit_request();
    }
    return door_tail[DOOR_PQ_ASK];
}

static ABI uintptr_t door_cursor(float *out, uint64_t entry) {
    if (!door_syms_ready || !entry || !door_title_mgr) return door_tail[DOOR_CURSOR];
    const uint64_t part = *(uint64_t *)(uintptr_t)(entry + 8);
    if (!part || *(uint32_t *)(uintptr_t)(part + 0x28) != door_syms[DS_PC_TITLE]) return door_tail[DOOR_CURSOR];
    uint32_t i = 1;
    while (i + 1 < door_title_count && door_copy[0][i] != door_syms[DS_PC_TITLE]) i++;
    if (i + 1 >= door_title_count) return door_tail[DOOR_CURSOR];
    const uint64_t above = door_entry(door_title_mgr, door_copy[0][i - 1]);
    const uint64_t below = door_entry(door_title_mgr, door_copy[0][i + 1]);
    if (!above || !below) return door_tail[DOOR_CURSOR];
    float a[2] = {0, 0}, b[2] = {0, 0};
    ((DoorPlace)(image + door_place))(a, above);      /* other rows: this hook passes them through */
    ((DoorPlace)(image + door_place))(b, below);
    out[0] = a[0] - door_cursor_shift(above) + door_cursor_shift(entry);
    out[1] = (a[1] + b[1]) * 0.5f;
    return door_tail[DOOR_CURSOR];
}

/* The overlay opened from the row closed: the list comes back at the next request. */
void tlg_door_closed(void) {
    if (__atomic_exchange_n(&door_from_list, 0, __ATOMIC_ACQ_REL)) __atomic_store_n(&door_show_pending, 1, __ATOMIC_RELEASE);
}
/* The pause menu ended (the door un-pauses the game): its list is gone, nothing to show again. */
void tlg_door_menu_gone(void) {
    __atomic_store_n(&door_from_list, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&door_show_pending, 0, __ATOMIC_RELEASE);
    door_extending = 0;
}
/* The row's text place while its list is on screen: 1080p pixels (left edge, middle). */
int tlg_door_label(float *x, float *y, int *title) {
    const uint64_t now = host_ticks_ms();
    if (!door_extending || __atomic_load_n(&door_from_list, __ATOMIC_ACQUIRE) || now - door_cursor_seen > 150 ||
        now - door_list_seen > 150)
        return 0;
    *x = 199.0f; *y = door_row; /* the other rows' text starts at 199 (measured at 3840x1600) */ *title = door_title;
    return 1;
}

/* A stub at `site` (`length` bytes, moved to the stub's tail as `replay`): saves the caller-saved
 * registers, flags and xmm0-15, runs `setup` then calls fn (System V); fn returns where to go on,
 * door_tail[slot] for the moved instruction and the code after the site. */
static int door_stub(uint64_t site, unsigned length, const unsigned char *setup, size_t nsetup, void *fn,
                     const unsigned char *replay, size_t nreplay, int slot) {
    unsigned char *stub = allocate(page_size), *s = stub;
    static const unsigned char pre[] = {0x48,0x8d,0x64,0x24,0x80, 0x50,0x51,0x52,0x56,0x57,0x41,0x50,0x41,0x51,
        0x41,0x52,0x41,0x53, 0x9c, 0x48,0x81,0xec,0x00,0x01,0x00,0x00};
    memcpy(s, pre, sizeof pre); s += sizeof pre;
    for (int r = 0; r < 16; r++) {                            /* movups [rsp+r*16], xmmR */
        *s++ = 0x0f; if (r >= 8) { s[-1] = 0x44; *s++ = 0x0f; }
        *s++ = 0x11; *s++ = (unsigned char)(0x84 | ((r & 7) << 3)); *s++ = 0x24;
        const int32_t off = r * 16; memcpy(s, &off, 4); s += 4;
    }
    memcpy(s, setup, nsetup); s += nsetup;
    *s++ = 0x48; *s++ = 0xb8; const uintptr_t to = (uintptr_t)fn; memcpy(s, &to, 8); s += 8;
    *s++ = 0xff; *s++ = 0xd0;                                 /* call rax */
    static const unsigned char keep[] = {0x48,0x89,0x84,0x24,0x50,0x01,0x00,0x00}; /* mov [rsp+150h], rax */
    memcpy(s, keep, sizeof keep); s += sizeof keep;
    for (int r = 0; r < 16; r++) {                            /* movups xmmR, [rsp+r*16] */
        *s++ = 0x0f; if (r >= 8) { s[-1] = 0x44; *s++ = 0x0f; }
        *s++ = 0x10; *s++ = (unsigned char)(0x84 | ((r & 7) << 3)); *s++ = 0x24;
        const int32_t off = r * 16; memcpy(s, &off, 4); s += 4;
    }
    /* add rsp, 100h; popfq; pop r11-r8 rdi rsi rdx rcx rax; lea rsp, [rsp+128]; jmp [rsp-128] */
    static const unsigned char post[] = {0x48,0x81,0xc4,0x00,0x01,0x00,0x00, 0x9d,
        0x41,0x5b,0x41,0x5a,0x41,0x59,0x41,0x58,0x5f,0x5e,0x5a,0x59,0x58,
        0x48,0x8d,0xa4,0x24,0x80,0x00,0x00,0x00, 0xff,0x64,0x24,0x80};
    memcpy(s, post, sizeof post); s += sizeof post;
    door_tail[slot] = (uintptr_t)s;
    memcpy(s, replay, nreplay); s += nreplay;
    *s++ = 0xff; *s++ = 0x25; memset(s, 0, 4); s += 4;
    const uintptr_t back = (uintptr_t)image + site + length; memcpy(s, &back, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) return 0;
    protect(stub, page_size, 5);
    const int32_t relative = (int32_t)delta;
    image[site] = 0xe9; memcpy(image + site + 1, &relative, 4);
    memset(image + site + 5, 0x90, length - 5);
    return 1;
}

static void install_pc_door(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_PC_DOOR");
    if (mode && !strtoul(mode, NULL, 0)) return;
    static const unsigned char list_b[7] = {0x4c,0x89,0xb5,0xa0,0xef,0xff,0xff},    /* mov [rbp-1060h], r14 */
        helper_b[7] = {0x4c,0x8b,0x3d,0x70,0x20,0xdc,0x00},                         /* mov r15, [rip+..] */
        choice_b[7] = {0x48,0x8d,0x1d,0x3a,0x79,0xdd,0x00},                         /* lea rbx, [rip+..] */
        req_b[6] = {0x8b,0x97,0x50,0x01,0x00,0x00},                                 /* mov edx, [rdi+150h] */
        epilogue_b[15] = {0x48,0x83,0xc4,0x08,0x5b,0x41,0x5c,0x41,0x5d,0x41,0x5e,0x41,0x5f,0x5d,0xc3},
        hash_b[8] = {0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x49}, intern_b[8] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56},
        place_b[11] = {0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x48,0x83,0xec,0x10},
        place_end_b[7] = {0x48,0x83,0xc4,0x10,0x5b,0x41,0x5e},                       /* add rsp, 10h; pop rbx; pop r14 */
        box_b[1] = {0x55};
    const struct { uint64_t at; const unsigned char *bytes; unsigned n; } checks[] = {
        {door_list_site, list_b, 7}, {door_helper_site, helper_b, 7}, {door_choice_site, choice_b, 7},
        {door_req_site, req_b, 6}, {door_req_epilogue, epilogue_b, 15}, {door_sym_hash, hash_b, 8},
        {door_sym_intern, intern_b, 8}, {door_req_hide, NULL, 16}, {door_pause_list_t, NULL, 24},
        {door_place, place_b, 11}, {door_place_end, place_end_b, 7}, {door_box, box_b, 1},
        {door_box_arg, NULL, 8}, {door_width_c, NULL, 8}};
    for (size_t i = 0; i < sizeof checks / sizeof *checks; i++)
        if (!mapped(segments, count, checks[i].at, checks[i].n) ||
            (checks[i].bytes && memcmp(image + checks[i].at, checks[i].bytes, checks[i].n))) {
            printf("PC Settings: no row in the Options menu (code signature mismatch at 0x%" PRIx64 ")\n", checks[i].at);
            return;
        }
    /* The moved rip-relative instructions become absolute: mov r15, imm64; mov r15, [r15] and mov rbx, imm64. */
    int32_t disp;
    memcpy(&disp, image + door_helper_site + 3, 4);
    const uintptr_t guard = (uintptr_t)image + door_helper_site + 7 + disp;
    unsigned char helper_r[13] = {0x49,0xbf}; memcpy(helper_r + 2, &guard, 8);
    helper_r[10] = 0x4d; helper_r[11] = 0x8b; helper_r[12] = 0x3f;
    memcpy(&disp, image + door_choice_site + 3, 4);
    const uintptr_t table = (uintptr_t)image + door_choice_site + 7 + disp;
    unsigned char choice_r[10] = {0x48,0xbb}; memcpy(choice_r + 2, &table, 8);
    static const unsigned char list_setup[] = {0x48,0x8d,0xbd,0x40,0xf7,0xff,0xff,   /* lea rdi, [rbp-8C0h] */
        0x48,0x8d,0xb5,0x3c,0xf7,0xff,0xff, 0x4c,0x89,0xe2};                        /* lea rsi, [rbp-8C4h]; mov rdx, r12 */
    static const unsigned char choice_setup[] = {0x4c,0x89,0xe7, 0x89,0xc6, 0x48,0x89,0xea}; /* rdi r12, esi eax, rdx rbp */
    static const unsigned char req_setup[] = {0x44,0x89,0xe2};                       /* mov edx, r12d */
    static const unsigned char place_setup[] = {0x4c,0x89,0xf7, 0x48,0x89,0xde};     /* mov rdi, r14; mov rsi, rbx */
    if (!door_stub(door_list_site, 7, list_setup, sizeof list_setup, (void *)door_list, list_b, 7, DOOR_LIST) ||
        !door_stub(door_helper_site, 7, NULL, 0, (void *)door_helper, helper_r, sizeof helper_r, DOOR_HELPER) ||
        !door_stub(door_choice_site, 7, choice_setup, sizeof choice_setup, (void *)door_choice, choice_r,
                   sizeof choice_r, DOOR_CHOICE) ||
        !door_stub(door_req_site, 6, req_setup, sizeof req_setup, (void *)door_request, req_b, 6, DOOR_REQUEST) ||
        !door_stub(door_place_end, 7, place_setup, sizeof place_setup, (void *)door_cursor, place_end_b, 7, DOOR_CURSOR)) {
        printf("PC Settings: no row in the Options menu (outside relative-jump range)\n");
        return;
    }
    printf("PC Settings: row in the game's Options menu ready\n");
}

static void install_pause_quit(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_PAUSE_QUIT");
    if (mode && !strtoul(mode, NULL, 0)) return;
    static const unsigned char fill_b[2] = {0x89,0x15},                                 /* mov [rip+..], edx */
        input_b[6] = {0x8b,0x80,0x7c,0x0e,0x00,0x00},                                    /* mov eax, [rax+0E7Ch] */
        ask_b[6] = {0x8b,0x88,0x7c,0x0e,0x00,0x00},                                      /* mov ecx, [rax+0E7Ch] */
        hash_b[8] = {0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x49}, intern_b[8] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56},
        sound_b[4] = {0x55,0x48,0x89,0xe5}, cursor_b[7] = {'c','u','r','s','o','l',0},
        decide_b[7] = {'d','e','c','i','d','e',0};
    const struct { uint64_t at; const unsigned char *bytes; unsigned n; } checks[] = {
        {pq_fill_site, fill_b, 2}, {pq_input_site, input_b, 6}, {pq_ask_site, ask_b, 6}, {pq_rows, NULL, 16},
        {pq_asks, NULL, 24}, {door_sym_hash, hash_b, 8}, {door_sym_intern, intern_b, 8}, {pq_sound, sound_b, 4},
        {pq_snd_cursor, cursor_b, 7}, {pq_snd_decide, decide_b, 7}};
    for (size_t i = 0; i < sizeof checks / sizeof *checks; i++)
        if (!mapped(segments, count, checks[i].at, checks[i].n) ||
            (checks[i].bytes && memcmp(image + checks[i].at, checks[i].bytes, checks[i].n))) {
            printf("Exit row: none in the pause menu (code signature mismatch at 0x%" PRIx64 ")\n", checks[i].at);
            return;
        }
    /* The table reads: lea rcx/rax, [rip+disp] onto the row table or the ask table. */
    int32_t disp;
    memcpy(&disp, image + pq_fill_site + 2, 4);
    int ok = pq_fill_site + 6 + (int64_t)disp == pq_rows + 12;
    for (int i = 0; i < 6 && ok; i++) {
        const unsigned char *at = image + pq_row_sites[i];
        memcpy(&disp, at + 3, 4);
        ok = at[0] == 0x48 && at[1] == 0x8d && (at[2] == 0x0d || at[2] == 0x05) &&
             pq_row_sites[i] + 7 + (int64_t)disp == pq_rows;
        at = image + pq_ask_sites[i];
        memcpy(&disp, at + 3, 4);
        ok = ok && at[0] == 0x48 && at[1] == 0x8d && (at[2] == 0x0d || at[2] == 0x05 || at[2] == 0x15) &&
             pq_ask_sites[i] + 7 + (int64_t)disp == pq_asks;
    }
    for (int i = 0; i < 4 && ok; i++) {
        const unsigned char *at = image + pq_loops[i].at;
        ok = at[0] == 0x49 && at[1] == 0x83 && at[2] == pq_loops[i].reg && at[3] == pq_loops[i].from;
    }
    if (!ok) {
        printf("Exit row: none in the pause menu (code signature mismatch in the row table's users)\n");
        return;
    }
    unsigned char *spare = allocate(page_size);
    pq_keys = (uint32_t *)spare;
    pq_ask_q = (uint64_t *)(spare + 32);
    pq_exit_q = (uint32_t *)(spare + 64);
    memcpy(pq_ask_q, image + pq_asks, 24);              /* relocated already: absolute pointers */
    pq_title_q = pq_ask_q[2];
    int32_t rows[6], asks[6];
    for (int i = 0; i < 6; i++) {
        const int64_t r = (int64_t)(uintptr_t)pq_keys - (int64_t)(uintptr_t)(image + pq_row_sites[i] + 7);
        const int64_t a = (int64_t)(uintptr_t)pq_ask_q - (int64_t)(uintptr_t)(image + pq_ask_sites[i] + 7);
        if (r < INT32_MIN || r > INT32_MAX || a < INT32_MIN || a > INT32_MAX) ok = 0;
        rows[i] = (int32_t)r; asks[i] = (int32_t)a;
    }
    static const unsigned char fill_setup[] = {0x89,0xd7};                              /* mov edi, edx */
    static const unsigned char input_setup[] = {0x48,0x89,0xc7,                          /* mov rdi, rax */
        0x48,0x8b,0xb5,0x18,0xff,0xff,0xff,                                             /* mov rsi, [rbp-0E8h] */
    0x48,0x8b,0x55,0xb0};                                                           /* mov rdx, [rbp-50h] (parts) */
    static const unsigned char ask_setup[] = {0x48,0x89,0xc7, 0x48,0x89,0xde};           /* mov rdi, rax; mov rsi, rbx */
    /* fill: the replaced store goes to the copy (pq_fill), so nothing is replayed */
    if (!ok || !door_stub(pq_fill_site, 6, fill_setup, sizeof fill_setup, (void *)pq_fill, fill_b, 0, DOOR_PQ_FILL) ||
        !door_stub(pq_input_site, 6, input_setup, sizeof input_setup, (void *)pq_input, input_b, 6, DOOR_PQ_INPUT) ||
        !door_stub(pq_ask_site, 6, ask_setup, sizeof ask_setup, (void *)pq_ask, ask_b, 6, DOOR_PQ_ASK)) {
        printf("Exit row: none in the pause menu (outside relative-jump range)\n");
        return;
    }
    for (int i = 0; i < 6; i++) {
        memcpy(image + pq_row_sites[i] + 3, &rows[i], 4);
        memcpy(image + pq_ask_sites[i] + 3, &asks[i], 4);
    }
    /* Only the two loops that send the rows their requests take the fifth row. The two that wait
     * until every row is done keep to the game's four: a row whose layout did not come up never
     * reports done, and the menu would wait for it forever (no way out of the pause menu). */
    for (int i = 0; i < 2; i++) image[pq_loops[i].at + 3] = (unsigned char)(pq_loops[i].from + 1);
    printf("Exit row: in the game's pause menu, under Back\n");
}

/* Exit Game row of the start menu (issue #164, asked by @TruePCgamer): the same row as the pause
 * menu's, under Options, in all three of the menu's lists (New Game/Options without a save,
 * Continue/Options, New Game/Continue/Options). The start menu (0x91dbd0) keeps its parts in a
 * list filled from a table of 11 part keys (0x5887400), and shows the rows a small list of part
 * numbers names (0x1538d98 {4,5}, 0x1538da0 {1,2}, 0x15af960 {3,4,5}), 2 or 3 of them. Ours is
 * part 11 (TitleMenu_EXITGAME: tlg_lua.cpp adds its entry, the launcher its layout, menu_rows.py):
 * - fill (0x91f270, the loop that looks every key's part up): reads a copy of the table with our
 *   key as its twelfth, and runs to 12 (0x91f4ba); without our part it stops at the game's 11;
 * - the three lists: copies that end with part 11 (the lea of each points at its copy);
 * - count (0x91de6a, "or esi, 2": the row count, 2 or 3): one more while the menu has our part.
 *   Every later use (cursor wrap, the loops over the rows) reads the count from the frame;
 * - input (0x91f82f, before the test of the decide flag): decide on our row asks "Exit game?"
 *   with the game's own New Game question. The game's own decide knows parts 1-5 only and does
 *   nothing for ours, so we set New Game's state (500: the rows leave) ourselves, and:
 *   - the question's part (number 6) trades places with ours (part 12, TitleMenu_EXITGAME_Q) in
 *     the menu's part list, so the game shows, waits for and hides our question; Yes and No are
 *     the game's own parts;
 *   - ask (0x91f74a, after the rows left): the question (state 800), not the game start (900);
 *   - sound (0x920be7): the plain decide sound, not the game start's;
 *   - Yes (seen at the count hook, before the game reads the pad in state 322h): quits like the
 *     quit key; the question stays until the game ends. No and cancel are the game's own way
 *     back to the list (state 300); there the two parts trade back and the cursor returns to
 *     our row.
 * TLG_PAUSE_QUIT=0 turns it off, with the pause menu's row. */
static const uint64_t tq_keys_game = 0x5887400, tq_fill_site = 0x91f270, tq_fill_end = 0x91f4ba,
                      tq_fill_done = 0x91f4c4, tq_count_site = 0x91de6a, tq_input_site = 0x91f82f,
                      tq_decide_site = 0x91faf9, tq_ask_site = 0x91f74a, tq_ask_yes = 0x91f77f,
                      tq_sound_site = 0x920be7, tq_sound_plain = 0x920c02,
                      tq_back_site = 0x91ee99, tq_back_next = 0x91eea5;
enum { TQ_GAME_ASK = 6, TQ_EXIT = 11, TQ_ASK = 12, TQ_PARTS = 13 /* our parts' numbers: the game's are 0-10 */ };
static const struct { uint64_t at, list; unsigned char reg; int n; int32_t rows[3]; } tq_lists[3] = {
    {0x91ddff, 0x1538d98, 0x0d, 2, {4, 5}}, {0x91de06, 0x1538da0, 0x15, 2, {1, 2}},
    {0x91de2b, 0x15af960, 0x0d, 3, {3, 4, 5}}};
static uint32_t *tq_keys;                               /* near: the game's 11 part keys and ours */
static uint32_t tq_extra;                               /* 1 while the menu has our row: added to its count */
static int tq_ready, tq_quit, tq_asking;
static int32_t tq_row;                                  /* the cursor on our row, for after a No */

/* Whether the menu's part manager ([menu+238h]: +58h part pointers, +60h count; a part's key at
 * +28h) made our part: the fill loop's own lookup. */
static int tq_has(uint64_t menu, int number) {
    const uint64_t mgr = menu ? *(uint64_t *)(uintptr_t)(menu + 0x238) : 0;
    const uint32_t key = tq_keys[number];
    if (!mgr || !key) return 0;
    const uint64_t parts = *(uint64_t *)(uintptr_t)(mgr + 0x58);
    const uint32_t n = *(uint32_t *)(uintptr_t)(mgr + 0x60);
    for (uint32_t i = 0; parts && i < n && n < 4096; i++) {
        const uint64_t part = *(uint64_t *)(uintptr_t)(parts + i * 8ull);
        if (part && *(uint32_t *)(uintptr_t)(part + 0x28) == key) return 1;
    }
    return 0;
}
/* The menu's part list ([menu+F8h], 30h bytes a part, [menu+100h] parts): the game's question
 * and ours trade places. */
static int tq_swap(uint64_t menu) {
    const uint64_t parts = *(uint64_t *)(uintptr_t)(menu + 0xf8);
    if (!parts || *(uint32_t *)(uintptr_t)(menu + 0x100) < TQ_PARTS) return 0;
    unsigned char keep[0x30], *a = (unsigned char *)(uintptr_t)(parts + TQ_GAME_ASK * 0x30ull),
                  *b = (unsigned char *)(uintptr_t)(parts + TQ_ASK * 0x30ull);
    memcpy(keep, a, sizeof keep);
    memcpy(a, b, sizeof keep);
    memcpy(b, keep, sizeof keep);
    return 1;
}
static void tq_yes(void) {
    if (tq_quit) return;
    tq_quit = 1;
    pq_play(pq_snd_decide);
    printf("Exit row: Yes in the start menu, quitting\n");
    tlg_pause_quit_request();
}
/* Every call of the menu, after the game filled its key table: the row count. [menu+100h] is the
 * number of parts the menu looked up (0 before the fill of this same call, 13 with ours). While
 * our question is up, also its Yes and its end. */
static ABI uintptr_t tq_count(uint64_t menu, uint64_t frame) {
    if (!tq_keys[TQ_EXIT]) {
        memcpy(tq_keys, image + tq_keys_game, TQ_EXIT * 4);
        tq_keys[TQ_EXIT] = pq_intern("TitleMenu_EXITGAME");
        tq_keys[TQ_ASK] = pq_intern("TitleMenu_EXITGAME_Q");
        printf("Exit row: start menu keys %u %u\n", tq_keys[TQ_EXIT], tq_keys[TQ_ASK]);
    }
    const uint32_t made = menu ? *(uint32_t *)(uintptr_t)(menu + 0x100) : 0;
    const uint32_t extra = tq_ready && (made == 0 || made >= TQ_PARTS) && tq_has(menu, TQ_EXIT) && tq_has(menu, TQ_ASK);
    if (extra != tq_extra) printf("Exit row: %s the start menu\n", extra ? "shown in" : "not in");
    tq_extra = extra;
    if (tq_asking && menu) {
        int32_t *state = (int32_t *)(uintptr_t)(menu + 0xe0), *cursor = (int32_t *)(uintptr_t)(menu + 0xe8);
        const int asked = *state >= 800 && *state <= 0x324;
        if (!asked && !(*state >= 500 && *state <= 502)) {      /* No or cancel: the list again */
            tq_swap(menu);
            tq_asking = 0;
            *cursor = tq_row;
            printf("Exit row: No in the start menu (state %d)\n", *state);
        } else if (asked && *cursor == 0) {                     /* on Yes */
            const uint64_t pad = frame ? *(uint64_t *)(uintptr_t)(frame - 0xd0) : 0;
            volatile uint32_t *flags = pad ? (volatile uint32_t *)(uintptr_t)(pad + 0xe7c) : NULL;
            const uint32_t f = flags ? *flags : 0;
            if (*state == 0x322 && (f & PQ_DECIDE)) {
                *flags = f & ~(uint32_t)PQ_DECIDE;              /* not the game start: the question stays */
                if (!(f & PQ_CANCEL)) tq_yes();
            } else if (*state > 0x322) {                        /* a Yes we did not see: never the game start */
                *state = 0x322;
                tq_yes();
            }
        }
    }
    return door_tail[DOOR_TQ_COUNT];
}
static ABI uintptr_t tq_fill(uint64_t index, uint64_t menu) {
    if (index == TQ_EXIT && !(tq_has(menu, TQ_EXIT) && tq_has(menu, TQ_ASK))) {
        printf("Exit row: none in the start menu (its parts were not made)\n");
        return (uintptr_t)image + tq_fill_done;        /* as the game's loop ends: 11 parts */
    }
    return door_tail[DOOR_TQ_FILL];
}
static ABI uintptr_t tq_input(uint32_t flags, uint64_t menu, uint64_t frame) {
    if (!tq_extra || tq_quit || tq_asking || !(flags & PQ_DECIDE) || !menu || !frame) return door_tail[DOOR_TQ_INPUT];
    const int32_t cursor = *(int32_t *)(uintptr_t)(menu + 0xe8);
    const int32_t *list = *(const int32_t **)(uintptr_t)(frame - 0xa0);
    const uint32_t rows = *(uint32_t *)(uintptr_t)(frame - 0xc8);
    if (list && cursor >= 0 && (uint32_t)cursor < rows && rows <= 4 && list[cursor] == TQ_EXIT && tq_swap(menu)) {
        tq_asking = 1;
        tq_row = cursor;
        *(int32_t *)(uintptr_t)(menu + 0xe0) = 500;     /* as New Game: the rows leave, then the question */
        printf("Exit row: chosen in the start menu, asking\n");
    }
    return door_tail[DOOR_TQ_INPUT];
}
static ABI uintptr_t tq_ask(void) {                     /* the rows left: our question, not the game start */
    return tq_asking ? (uintptr_t)image + tq_ask_yes : door_tail[DOOR_TQ_ASK];
}
/* The question closed on No: the game puts its cursor on its second row there, before it shows the
 * rows again. After our question it goes back on our row instead. */
static ABI uintptr_t tq_back(uint64_t menu) {
    if (!tq_asking || !menu) return door_tail[DOOR_TQ_BACK];
    *(int32_t *)(uintptr_t)(menu + 0xe8) = tq_row;
    return (uintptr_t)image + tq_back_next;
}
static ABI uintptr_t tq_sound(void) {
    return tq_asking ? (uintptr_t)image + tq_sound_plain : door_tail[DOOR_TQ_SOUND];
}

static void install_title_quit(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_PAUSE_QUIT");
    if (mode && !strtoul(mode, NULL, 0)) return;
    static const unsigned char fill_b[7] = {0x48,0x8d,0x05,0x89,0x81,0xf6,0x04},        /* lea rax, [rip+..] */
        end_b[10] = {0x49,0x83,0xff,0x0b, 0x0f,0x85,0xac,0xfd,0xff,0xff},                /* cmp r15, 11; jne fill */
        done_b[3] = {0x48,0x8b,0x05},                                                    /* mov rax, [rip+..] */
        count_b[9] = {0x83,0xce,0x02, 0x89,0xbd,0x0c,0xff,0xff,0xff},                    /* or esi, 2; mov [rbp-0F4h], edi */
        input_b[14] = {0x49,0x63,0x84,0x24,0xe8,0x00,0x00,0x00,                          /* movsxd rax, [r12+0E8h] */
                       0xf7,0xc1,0x00,0x00,0x02,0x00},                                   /* test ecx, 20000h */
        decide_b[10] = {0x48,0x8b,0x8d,0x60,0xff,0xff,0xff, 0x8b,0x0c,0x81},             /* mov rcx, [rbp-0A0h]; mov ecx, [rcx+4*rax] */
        hash_b[8] = {0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x49}, intern_b[8] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56},
        sound_b[4] = {0x55,0x48,0x89,0xe5}, snd_b[7] = {'d','e','c','i','d','e',0},
        ask_b[11] = {0x41,0x83,0xbc,0x24,0x40,0x02,0x00,0x00,0x00, 0x75,0x14},           /* cmp dword [r12+240h], 0; jne start */
        ask_yes_b[8] = {0x41,0xc7,0x84,0x24,0xe0,0x00,0x00,0x00},                        /* mov dword [r12+0E0h], 800 */
        sound_at_b[11] = {0x41,0x83,0xbc,0x24,0x40,0x02,0x00,0x00,0x00, 0x74,0x10},      /* the same cmp; je plain */
        back_b[12] = {0x41,0xc7,0x84,0x24,0xe8,0x00,0x00,0x00,0x01,0x00,0x00,0x00},      /* mov dword [r12+0E8h], 1 */
        plain_b[7] = {0x4c,0x89,0xa5,0x58,0xff,0xff,0xff};                               /* mov [rbp-0A8h], r12 */
    const struct { uint64_t at; const unsigned char *bytes; unsigned n; } checks[] = {
        {tq_fill_site, fill_b, 7}, {tq_fill_end, end_b, 10}, {tq_fill_done, done_b, 3}, {tq_count_site, count_b, 9},
        {tq_input_site, input_b, 14}, {tq_decide_site, decide_b, 10}, {tq_keys_game, NULL, 44},
        {tq_ask_site, ask_b, 11}, {tq_ask_yes, ask_yes_b, 8}, {tq_sound_site, sound_at_b, 11}, {tq_sound_plain, plain_b, 7}, {tq_back_site, back_b, 12},
        {door_sym_hash, hash_b, 8}, {door_sym_intern, intern_b, 8}, {pq_sound, sound_b, 4}, {pq_snd_decide, snd_b, 7},
        {tq_lists[0].at, NULL, 7}, {tq_lists[1].at, NULL, 7}, {tq_lists[2].at, NULL, 7},
        {tq_lists[0].list, NULL, 8}, {tq_lists[1].list, NULL, 8}, {tq_lists[2].list, NULL, 12}};
    for (size_t i = 0; i < sizeof checks / sizeof *checks; i++)
        if (!mapped(segments, count, checks[i].at, checks[i].n) ||
            (checks[i].bytes && memcmp(image + checks[i].at, checks[i].bytes, checks[i].n))) {
            printf("Exit row: none in the start menu (code signature mismatch at 0x%" PRIx64 ")\n", checks[i].at);
            return;
        }
    int32_t disp;
    memcpy(&disp, image + tq_fill_site + 3, 4);
    int ok = tq_fill_site + 7 + (int64_t)disp == tq_keys_game;
    for (int i = 0; i < 3 && ok; i++) {                 /* lea rcx/rdx, [rip+disp] onto the list, and the list itself */
        const unsigned char *at = image + tq_lists[i].at;
        memcpy(&disp, at + 3, 4);
        ok = at[0] == 0x48 && at[1] == 0x8d && at[2] == tq_lists[i].reg &&
             tq_lists[i].at + 7 + (int64_t)disp == tq_lists[i].list &&
             !memcmp(image + tq_lists[i].list, tq_lists[i].rows, tq_lists[i].n * 4);
    }
    if (!ok) {
        printf("Exit row: none in the start menu (code signature mismatch in the row lists)\n");
        return;
    }
    unsigned char *spare = allocate(page_size);
    tq_keys = (uint32_t *)spare;
    int32_t (*lists)[4] = (int32_t (*)[4])(spare + 64);
    int32_t to[3];
    for (int i = 0; i < 3; i++) {
        memcpy(lists[i], tq_lists[i].rows, tq_lists[i].n * 4);
        lists[i][tq_lists[i].n] = TQ_EXIT;
        const int64_t d = (int64_t)(uintptr_t)lists[i] - (int64_t)(uintptr_t)(image + tq_lists[i].at + 7);
        if (d < INT32_MIN || d > INT32_MAX) ok = 0;
        to[i] = (int32_t)d;
    }
    /* count: the moved "or esi, 2; mov [rbp-0F4h], edi" with our row added between them:
     * mov rdx, &tq_extra; add esi, [rdx] (rdx is free there: the game loads it again before its next use). */
    const uintptr_t extra = (uintptr_t)&tq_extra, keys = (uintptr_t)tq_keys;
    unsigned char count_r[21] = {0x83,0xce,0x02, 0x48,0xba};
    memcpy(count_r + 5, &extra, 8);
    count_r[13] = 0x03; count_r[14] = 0x32;
    memcpy(count_r + 15, count_b + 3, 6);
    unsigned char fill_r[10] = {0x48,0xb8};             /* mov rax, our key table */
    memcpy(fill_r + 2, &keys, 8);
    static const unsigned char count_setup[] = {0x4c,0x89,0xe7, 0x48,0x89,0xee};         /* mov rdi, r12; mov rsi, rbp */
    static const unsigned char fill_setup[] = {0x4c,0x89,0xff, 0x4c,0x89,0xe6};          /* mov rdi, r15; mov rsi, r12 */
    static const unsigned char input_setup[] = {0x89,0xcf, 0x4c,0x89,0xe6, 0x48,0x89,0xea}; /* edi ecx, rsi r12, rdx rbp */
    if (!ok || !door_stub(tq_count_site, 9, count_setup, sizeof count_setup, (void *)tq_count, count_r,
                          sizeof count_r, DOOR_TQ_COUNT) ||
        !door_stub(tq_fill_site, 7, fill_setup, sizeof fill_setup, (void *)tq_fill, fill_r, sizeof fill_r, DOOR_TQ_FILL) ||
        !door_stub(tq_input_site, 8, input_setup, sizeof input_setup, (void *)tq_input, input_b, 8, DOOR_TQ_INPUT) ||
        !door_stub(tq_ask_site, 9, ask_b, 0, (void *)tq_ask, ask_b, 9, DOOR_TQ_ASK) ||
        !door_stub(tq_sound_site, 9, ask_b, 0, (void *)tq_sound, sound_at_b, 9, DOOR_TQ_SOUND) ||
        !door_stub(tq_back_site, 12, count_setup, 3, (void *)tq_back, back_b, 12, DOOR_TQ_BACK)) {
        printf("Exit row: none in the start menu (outside relative-jump range)\n");
        return;
    }
    for (int i = 0; i < 3; i++) memcpy(image + tq_lists[i].at + 3, &to[i], 4);
    image[tq_fill_end + 3] = TQ_PARTS;
    tq_ready = 1;
    printf("Exit row: in the game's start menu, under Options\n");
}

/* TLGPATCH (tlg_patches.py): the patches' image base, then byte writes at image offsets, applied
 * after relocation. A write may replace a whole base-relative pointer slot (60/90 FPS++ swap
 * function pointers): the patch holds the address at the patches' base, rebased here. */
static void apply_patches(const char *path, Segment *segments, uint64_t ns, const Reloc *relocs, uint64_t nr) {
    FILE *f=fopen(path,"rb");
    char magic[8];
    if (!f || fread(magic,1,8,f)!=8 || memcmp(magic,"TLGPATCH",8)) fail("invalid patch file");
    uint64_t base=read64(f), count=read64(f), bytes=0, rebased=0;
    unsigned char data[4096];
    for (uint64_t i=0;i<count;++i) {
        uint64_t offset=read64(f), length=read64(f);
        if (!length || length>sizeof(data) || !mapped(segments,ns,offset,length) || fread(data,1,length,f)!=length)
            fail("bad patch entry");
        uint64_t slots[sizeof(data)/8]; size_t nslots=0;
        for (uint64_t r=0;r<nr;++r) {
            if (!(relocs[r].target<offset+length && offset<relocs[r].target+8)) continue;
            uint64_t target=relocs[r].target, value;
            if (relocs[r].kind || target<offset || target+8>offset+length) fail("patch overlaps a relocation");
            memcpy(&value,data+(target-offset),8);
            if (value<base || !mapped(segments,ns,value-base,1)) fail("patch writes a pointer outside the image");
            slots[nslots++]=target;
        }
        memcpy(image+offset,data,length);
        for (size_t s=0;s<nslots;++s) {
            uint64_t value;
            memcpy(&value,image+slots[s],8);
            value=(uint64_t)(uintptr_t)image+(value-base);
            memcpy(image+slots[s],&value,8);
        }
        rebased+=nslots;
        bytes+=length;
    }
    if (fgetc(f)!=EOF) fail("trailing data in patch file");
    fclose(f);
    printf("Patches: %" PRIu64 " writes, %" PRIu64 " bytes applied, %" PRIu64 " pointers rebased\n",count,bytes,rebased);
}
/* Restarts the game with TLG_RESTART_COMMAND, the launch command line (the settings menu: a new
 * render resolution is a patch applied at start). Descriptors are closed first so the old GPU device and its memory are
 * released before the new process opens its own. */
void runtime_restart(void) {
    tlggpu_flush_cache();
    fflush(NULL);
#ifdef _WIN32
    const char *command=getenv("TLG_RESTART_COMMAND");
    puts("Runtime: restarting through TLG_RESTART_COMMAND");
    if (!command || !*command) { fputs("runtime_restart: TLG_RESTART_COMMAND is not set\n",stderr); _exit(1); }
    char *line=_strdup(command);
    /* Same output handles: a launcher reading the game's log keeps reading the new launch. */
    STARTUPINFOA startup={.cb=sizeof(startup),.dwFlags=STARTF_USESTDHANDLES,
                          .hStdInput=GetStdHandle(STD_INPUT_HANDLE),.hStdOutput=GetStdHandle(STD_OUTPUT_HANDLE),
                          .hStdError=GetStdHandle(STD_ERROR_HANDLE)};
    PROCESS_INFORMATION process;
    if (!line || !CreateProcessA(NULL,line,NULL,NULL,TRUE,0,NULL,NULL,&startup,&process)) {
        fprintf(stderr,"runtime_restart: CreateProcess failed (%lu)\n",GetLastError()); _exit(1);
    }
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
    TerminateProcess(GetCurrentProcess(),0);
#else
    const char *command=getenv("TLG_RESTART_COMMAND");
    if (!command || !*command) { fputs("runtime_restart: TLG_RESTART_COMMAND is not set\n",stderr); _exit(1); }
    puts("Runtime: restarting through TLG_RESTART_COMMAND");
    /* Mark the descriptors close-on-exec instead of closing them now: the GPU and window threads still
     * run until exec, and a closed X connection under them crashed the restart after the ending (#149,
     * XIO error then swapchain timeout, exit code 23). exec closes them all at once. Kernels before 5.11
     * lack the flag: close them now as before. */
#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1u << 2)
#endif
    if (syscall(SYS_close_range, 3u, ~0u, CLOSE_RANGE_CLOEXEC) != 0)
        syscall(SYS_close_range, 3u, ~0u, 0u);
    execl("/bin/sh", "sh", "-c", command, (char *)NULL);
    perror("runtime_restart: exec");
    _exit(1);
#endif
}

/* The guest code needs the PS4's instruction sets (#33, #66); TLG_CPU_CHECK=0 skips this. A
 * missing fatal set prints STOP and returns 0; the rewritable ones go to cpu_missing_sets, named
 * in missing. */
static int cpu_supported(char *missing, size_t size) {
    missing[0] = 0;
    const char *check = getenv("TLG_CPU_CHECK");
    if (check && !strcmp(check, "0")) return 1;
    const CpuFeatureWords words = cpu_feature_words();
    if (cpu_missing_fatal(words, missing, size)) {
        printf("STOP: this CPU lacks instruction sets the game's code uses: %s "
               "(Intel Sandy Bridge 2011 or newer, or AMD FX or newer, is needed)\n", missing);
        return 0;
    }
    cpu_missing_sets = cpu_missing_rewritable(words, missing, size);
    return 1;
}

/* tlg: system specs at the top of every log, Advanced logging or not (#79): CPU model and
 * threads, RAM, OS. The GPU, VRAM and driver line comes from the Vulkan instance. */
static void log_system_specs(void) {
    char brand[49] = {0};
    unsigned regs[4];
    if (__get_cpuid(0x80000000, &regs[0], &regs[1], &regs[2], &regs[3]) && regs[0] >= 0x80000004) {
        for (unsigned leaf = 0; leaf < 3; ++leaf) {
            __get_cpuid(0x80000002 + leaf, &regs[0], &regs[1], &regs[2], &regs[3]);
            memcpy(brand + leaf * 16, regs, 16);
        }
    }
    const char *cpu = brand;
    while (*cpu == ' ') ++cpu;
    for (size_t n = strlen(brand); n && brand[n - 1] == ' '; --n) brand[n - 1] = 0;
    unsigned long long ram_mib = 0, ram_free_mib = 0;
    unsigned threads = 0;
    char os[96] = "unknown";
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    threads = si.dwNumberOfProcessors;
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) {
        ram_mib = ms.ullTotalPhys >> 20;
        ram_free_mib = ms.ullAvailPhys >> 20;
    }
    /* GetVersionEx lies past Windows 8 without a manifest; RtlGetVersion does not. */
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    RtlGetVersionFn rtl_get_version =
        (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW ver = {.dwOSVersionInfoSize = sizeof ver};
    if (rtl_get_version && rtl_get_version(&ver) == 0) {
        snprintf(os, sizeof os, "Windows %lu.%lu build %lu", ver.dwMajorVersion, ver.dwMinorVersion,
                 ver.dwBuildNumber);
    }
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    threads = n > 0 ? (unsigned)n : 0;
    long pages = sysconf(_SC_PHYS_PAGES), avail = sysconf(_SC_AVPHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0) ram_mib = ((unsigned long long)pages * page) >> 20;
    if (avail > 0 && page > 0) ram_free_mib = ((unsigned long long)avail * page) >> 20;
    FILE *f = fopen("/etc/os-release", "r");
    if (f) {
        char line[160];
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                char *v = line + 12;
                if (*v == '"') ++v;
                v[strcspn(v, "\"\n")] = 0;
                snprintf(os, sizeof os, "%.95s", v); /* os[96]: gcc -Werror=format-truncation */
                break;
            }
        }
        fclose(f);
    }
#endif
    printf("System: CPU %s, %u threads; RAM %llu MiB (%llu MiB free); OS %s\n",
           *cpu ? cpu : "unknown", threads, ram_mib, ram_free_mib, os);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
#ifndef _WIN32
    /* Keep host heap objects handed to the guest (thread handles, TLS) in the
       non-PIE brk heap, i.e. below 1 TiB: the guest packs pointers into 40 bits. */
    mallopt(M_ARENA_MAX,1);
    mallopt(M_MMAP_THRESHOLD,32*1024*1024);
#endif
    if (argc == 2 && !strcmp(argv[1], "--vulkan-only")) return vulkan_smoke();
    if (argc == 3 && !strcmp(argv[1], "--zar-list")) return zar_list(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--zar-serve")) return zar_serve(argv[2]);
    if (argc == 5 && !strcmp(argv[1], "--zar-extract")) return zar_extract(argv[2], argv[3], argv[4]);
    if (argc == 4 && !strcmp(argv[1], "--zar-pack")) return zarchive_pack(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--import-shaders")) return tlg_import_shaders(argv[2], argv[3]);
    if (argc == 6 && !strcmp(argv[1], "--import-shaders")) return tlg_import_shaders_list(argv[2], argv[3], argv[4], argv[5], 0, 1);
    if (argc == 8 && !strcmp(argv[1], "--import-shaders"))
        return tlg_import_shaders_list(argv[2], argv[3], argv[4], argv[5], (unsigned)strtoul(argv[6], NULL, 10), (unsigned)strtoul(argv[7], NULL, 10));
    if (argc == 4 && !strcmp(argv[1], "--compare-meta")) return tlg_compare_meta(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--same-permutation")) return tlg_same_permutation(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--portable-recipes")) return tlg_portable_recipes(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "--keys-from-portable")) return tlg_keys_from_portable(argv[2]);
    if (argc == 7 && !strcmp(argv[1], "--prebuild")) return tlg_prebuild(argv[2], argv[3], argv[4], argv[5], (unsigned)strtoul(argv[6], NULL, 10));
    char missing[128];
    if (argc == 2 && !strcmp(argv[1], "--cpu-features")) {
        if (!cpu_supported(missing, sizeof missing)) return 20;
        if (cpu_missing_sets) printf("CPU: missing %s\n", missing);
        else puts("CPU: complete");
        return 0;
    }
#ifdef _WIN32
    /* The PS4 user range must stay free of host allocations (GPU driver, heaps), and the guest
     * TCB needs one of the 64 TEB TLS slots before DLLs (Vulkan drivers) take them. */
    runtime_memory_reserve();
    runtime_thread_tcb_offset();
#endif
    int cpu_only = 0, strict_imports = 0, check_imports = 0;
    unsigned timeout_seconds = 10;
    const char *content_profile=NULL, *app0=NULL, *user_dir=NULL, *patch_file=NULL, *isa_file=NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--cpu-only")) cpu_only = 1;
        else if (!strcmp(argv[i], "--strict-imports")) strict_imports = 1;
        else if (!strcmp(argv[i], "--check-imports")) check_imports = 1;
        else if (!strcmp(argv[i], "--content-profile") && i+1<argc) content_profile=argv[++i];
        else if (!strcmp(argv[i], "--app0") && i+1<argc) app0=argv[++i];
        else if (!strcmp(argv[i], "--user") && i+1<argc) user_dir=argv[++i];
        else if (!strcmp(argv[i], "--patches") && i+1<argc) patch_file=argv[++i];
        else if (!strcmp(argv[i], "--isa-rewrite") && i+1<argc) isa_file=argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i+1<argc) timeout_seconds=(unsigned)strtoul(argv[++i],NULL,10);
        else { fprintf(stderr, "Unknown option: %s\n", argv[i]); return 1; }
    }
    if (argc < 2) {
        fprintf(stderr, "Usage: %s boot.bin [--cpu-only] [--strict-imports] [--check-imports] [--content-profile file] [--app0 dir] [--user dir] [--patches file] [--isa-rewrite file] [--timeout seconds] | --vulkan-only | --cpu-features\n", argv[0]);
        return 1;
    }
    log_system_specs();
#ifdef _WIN32
    /* Issue #169: Windows power saving (power throttling / EcoQoS) may run a process's threads at
     * low clocks and on efficiency cores, more so when its window is not in front. The game opts
     * out, and the process runs a class above normal for the CPU and the GPU: ported from
     * bloodborne_pc's RaiseProcessPriority (posix_win32.cpp, on by default there), thanks to
     * @deadinside28. Windows 10 refuses the timer resolution flag (Windows 11 only): then execution
     * speed alone. TLG_POWER_THROTTLING=1 keeps Windows' default; TLG_PROCESS_PRIORITY=normal|above|high
     * (default above). */
    {
        const char *p = getenv("TLG_POWER_THROTTLING");
        if (p && p[0] == '1') {
            printf("Power throttling: Windows default (TLG_POWER_THROTTLING=1)\n");
        } else {
            struct { ULONG Version, ControlMask, StateMask; } state = {
                1u /* PROCESS_POWER_THROTTLING_CURRENT_VERSION */,
                0x1u | 0x4u /* EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION */, 0u};
            typedef BOOL (WINAPI *set_info_fn)(HANDLE, int, LPVOID, DWORD);
            set_info_fn set = (set_info_fn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                                 "SetProcessInformation");
            BOOL ok = set && set(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &state, sizeof state);
            if (set && !ok) {
                state.ControlMask = 0x1u;
                ok = set(GetCurrentProcess(), 4, &state, sizeof state);
            }
            printf("Power throttling: off for this process (%s)\n", ok ? "ok" : "refused");
        }
        const char *pp = getenv("TLG_PROCESS_PRIORITY");
        if (pp && (!strcmp(pp, "normal") || !strcmp(pp, "0"))) {
            printf("Process priority: normal (TLG_PROCESS_PRIORITY=%s)\n", pp);
        } else {
            const int high = pp && !strcmp(pp, "high");
            const BOOL cpu = SetPriorityClass(GetCurrentProcess(),
                                              high ? HIGH_PRIORITY_CLASS : ABOVE_NORMAL_PRIORITY_CLASS);
            /* gdi32's D3DKMTSetProcessSchedulingPriorityClass: 3 above normal, 4 high. */
            typedef LONG (WINAPI *gpu_prio_fn)(HANDLE, int);
            int gpu = 0;
            HMODULE gdi = LoadLibraryA("gdi32.dll");
            gpu_prio_fn gpu_prio = gdi ? (gpu_prio_fn)(void *)GetProcAddress(
                                             gdi, "D3DKMTSetProcessSchedulingPriorityClass") : NULL;
            if (gpu_prio) gpu = gpu_prio(GetCurrentProcess(), high ? 4 : 3) == 0;
            printf("Process priority: %s (CPU %s, GPU %s)\n", high ? "high" : "above normal",
                   cpu ? "set" : "refused", gpu ? "set" : "refused");
        }
    }
#endif
    if (!cpu_supported(missing, sizeof missing)) return 20;
    if (cpu_missing_sets) printf("CPU: missing %s\n", missing);
    /* TLG_ISA_REWRITE=0 never rewrites, =1 rewrites every emulated site (MOVBE,
     * BMI1, LZCNT, SSE4A: a test on a complete CPU; F16C left out, its sites are never emulated), a
     * list such as "sse4a" or "movbe,bmi1" rewrites those sets; by default the sets the CPU lacks. */
    const char *policy = getenv("TLG_ISA_REWRITE");
    int policy_valid;
    const unsigned isa_forced = cpu_sets_named(policy, &policy_valid);
    if (!policy_valid) printf("ISA: TLG_ISA_REWRITE=%s ignored (use 0, 1 or a list of movbe, bmi1, lzcnt, sse4a)\n", policy);
    const int forced = isa_forced != 0;
    unsigned isa_sets = forced ? isa_forced | cpu_missing_sets : policy && !strcmp(policy, "0") ? 0 : cpu_missing_sets;
    if (cpu_missing_sets && !isa_sets) {
        printf("STOP: this CPU lacks %s and the rewrite is disabled (TLG_ISA_REWRITE=0)\n", missing);
        return 20;
    }
    if (cpu_missing_sets && !isa_file) {
        printf("STOP: this CPU lacks %s and no rewrite table matches the image\n", missing);
        return 20;
    }
    /* Red-zone protection (scripts/red_zone.py, the table's G3RZONE1 section): guest code keeps data
     * below rsp (SysV red zone) and Windows' exception dispatch overwrites it on every fault (#29,
     * #41). On by default on Windows; TLG_RED_ZONE_REWRITE=1 forces it (Linux tests, with
     * TLG_CLOBBER_RED_ZONE), =0 turns it off. */
    const char *red_zone_policy = getenv("TLG_RED_ZONE_REWRITE");
#ifdef _WIN32
    int red_zone_on = !(red_zone_policy && !strcmp(red_zone_policy, "0"));
#else
    int red_zone_on = red_zone_policy && !strcmp(red_zone_policy, "1");
#endif
    if (content_profile) {
        FILE *profile=fopen(content_profile,"rb");
        unsigned char data[28];
        if (!profile) fail("cannot open content profile");
        if (fread(data,1,sizeof(data),profile)!=sizeof(data) || fgetc(profile)!=EOF || memcmp(data,"G3CONT01",8)) fail("invalid content profile");
        fclose(profile);
        uint32_t values[5];
        for (unsigned i=0;i<5;++i) {
            unsigned char *p=data+8+i*4;
            values[i]=(uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
        }
        runtime_content_configure(values);
    }
    if (app0) {
        runtime_file_configure(app0, user_dir ? user_dir : "user");
        char id[16]="";
        if (sfo_value(app0,"INSTALL_DIR_SAVEDATA",id,sizeof(id),NULL) || sfo_value(app0,"TITLE_ID",id,sizeof(id),NULL))
            runtime_savedata_configure(id);
    }
    tlggpu_register_kernel();
#ifdef _WIN32
    SYSTEM_INFO system_info; GetSystemInfo(&system_info); page_size = system_info.dwPageSize;
    minidump_setup();
    AddVectoredExceptionHandler(1, vectored_fault);
    SetUnhandledExceptionFilter(unhandled_fault);
    signal(SIGABRT, fatal_abort);
    test_crash_setup();
    if (getenv("TLG_STRICT_HANDLES")) {
        PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY strict={0};
        strict.RaiseExceptionOnInvalidHandleReference=1;
        strict.HandleExceptionsPermanentlyEnabled=1;
        if (!SetProcessMitigationPolicy(ProcessStrictHandleCheckPolicy,&strict,sizeof(strict)))
            fprintf(stderr,"TLG_STRICT_HANDLES: policy not set (%lu)\n",GetLastError());
    }
    (void)timeout_seconds; /* no watchdog on Windows */
#else
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    {
        const char *clobber = getenv("TLG_CLOBBER_RED_ZONE");
        long bytes = clobber ? strtol(clobber, NULL, 0) : 0;
        clobber_red_zone = bytes == 1 ? 128 : bytes > 0 && bytes <= 65536 ? (unsigned)bytes : 0;
        if (clobber_red_zone) {
            printf("Test: fault handler zeroes %u bytes below the guest rsp (TLG_CLOBBER_RED_ZONE)\n", clobber_red_zone);
            runtime_set_thread_start_hook(clobber_thread_init);
        }
    }
    struct sigaction sa = {0}; sa.sa_sigaction = fault; sa.sa_flags = SA_SIGINFO | (clobber_red_zone > 128 ? SA_ONSTACK : 0);
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL); /* int3 ISA sites */
    /* A guest divide by zero (SIGFPE, the signal behind the load crash of issue #19) and an abort()
     * from the host runtime (SIGABRT, where an uncaught C++ exception or a failed assert ends up)
     * used to kill the process with the default action: no report, and the buffered log lost. Both
     * end in the report below now, so a crash always leaves a fault line to read. */
    sigaction(SIGFPE, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
    Dl_info self_info;
    if (dladdr((void *)main,&self_info)) exe_base=(uintptr_t)self_info.dli_fbase;
    struct sigaction dump = {0}; dump.sa_sigaction = thread_dump; dump.sa_flags = SA_SIGINFO|SA_RESTART;
    sigemptyset(&dump.sa_mask); sigaction(SIGUSR2, &dump, NULL);
    struct sigaction request = {0}; request.sa_sigaction = dump_request; request.sa_flags = SA_SIGINFO|SA_RESTART;
    sigemptyset(&request.sa_mask); sigaction(SIGUSR1, &request, NULL);
    struct sigaction alarm_action = {0}; alarm_action.sa_sigaction = watchdog; alarm_action.sa_flags = SA_SIGINFO;
    sigemptyset(&alarm_action.sa_mask); sigaction(SIGALRM, &alarm_action, NULL);
    alarm(timeout_seconds); /* 0 disables the watchdog */
#endif
    FILE *f = fopen(argv[1], "rb");
    if (!f) fail("cannot open boot file; run prepare.py first");
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || (memcmp(magic, "G3PROBE1", 8) && memcmp(magic, "G3PROBE2", 8) && memcmp(magic,"G3PROBE3",8) && memcmp(magic,"G3PROBE4",8) && memcmp(magic,"G3PROBE5",8))) fail("bad boot file signature");
    uint64_t size = read64(f), entry = read64(f), ns = read64(f), nr = read64(f);
    import_count = read64(f);
    uint64_t capabilities = memcmp(magic, "G3PROBE1", 8) ? read64(f) : 0;
    if (capabilities & ~UINT64_C(1)) fail("unknown runtime capabilities");
    runtime_start(strict_imports ? 0 : capabilities);
    if (!size || size > 512*1024*1024 || entry >= size || !ns || ns > 64 || nr > 1000000 || import_count > 100000)
        fail("boot file limits exceeded");
    int multi=!memcmp(magic,"G3PROBE5",8);
    int linked=!memcmp(magic,"G3PROBE3",8) || !memcmp(magic,"G3PROBE4",8) || multi;
    int native_libc=linked && !strict_imports && (capabilities&1);
    uint64_t main_tls[4]={0};
    uint64_t nb=0,procparam=0;
    uint64_t *bindings=calloc(import_count ? import_count : 1,sizeof(*bindings));
    uint64_t *binding_kinds=calloc(import_count ? import_count : 1,sizeof(*binding_kinds));
    if (!bindings || !binding_kinds) fail("allocation failed");
    if (multi) {
        /* G3PROBE5: procparam, eboot TLS, module table, bindings (link_modules.py). */
        procparam=read64(f);
        for (int i=0;i<4;++i) main_tls[i]=read64(f);
        module_count=read64(f);
        if (!module_count || module_count>sizeof(modules)/sizeof(*modules)) fail("invalid module count");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            x->base=read64(f); x->size=read64(f); x->init=read64(f); x->tls_address=read64(f);
            x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=read64(f);
        }
        nb=read64(f);
    } else if (linked) {
        LinkedModule *x=&modules[0];
        module_count=1;
        x->base=read64(f); x->size=read64(f); x->init=read64(f);
        x->tls_address=read64(f); x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=2; nb=read64(f);
        procparam=read64(f);
        if (!memcmp(magic,"G3PROBE4",8)) for (int i=0;i<4;++i) main_tls[i]=read64(f);
    }
    if (linked) {
        if (main_tls[1]>main_tls[2] || main_tls[2]>1024*1024 || main_tls[0]>size ||
            main_tls[1]>size-main_tls[0] || (main_tls[3] & (main_tls[3]-1)) || main_tls[3]>4096)
            fail("invalid eboot TLS metadata");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            if (x->base>=size || !x->size || x->size>size-x->base || x->init<x->base || x->init-x->base>=x->size ||
                (x->tls_module && (x->tls_address>=size || x->tls_memsz>size-x->tls_address || x->tls_memsz>1024*1024 ||
                                   x->tls_filesz>x->tls_memsz || x->tls_module<2 || x->tls_module>7)))
                fail("invalid linked module metadata");
        }
        if (nb>import_count) fail("invalid binding count");
        for (uint64_t i=0;i<nb;++i) {
            uint64_t index=read64(f),address=read64(f),kind=read64(f);
            int inside=0;
            for (uint64_t m=0;m<module_count;++m)
                if (address>=modules[m].base && address-modules[m].base<modules[m].size) inside=1;
            if (index>=import_count || !inside || (kind!=1 && kind!=2) || bindings[index]) fail("invalid native binding");
            bindings[index]=address; binding_kinds[index]=kind;
        }
    }
    Segment *segments = calloc(ns, sizeof(*segments));
    Reloc *relocs = calloc(nr ? nr : 1, sizeof(*relocs));
    names = calloc(import_count ? import_count : 1, sizeof(*names));
    if (!segments || !relocs || !names) fail("allocation failed");
    for (uint64_t i = 0; i < ns; ++i) {
        segments[i].address = read64(f);
        segments[i].size = read64(f);
        segments[i].flags = read64(f);
        if (segments[i].address > size || segments[i].size > size - segments[i].address ||
            segments[i].address % page_size || segments[i].flags > 7) fail("bad segment");
    }
    if (fread(names, 128, import_count, f) != import_count) fail("truncated import names");
    for (uint64_t i = 0; i < import_count; ++i)
        if (!memchr(names[i], 0, 128)) fail("unterminated import name");
    for (uint64_t i = 0; i < nr; ++i) {
        relocs[i].target = read64(f);
        relocs[i].kind = read64(f);
        relocs[i].value = read64(f);
        relocs[i].addend = read64(f);
        if (!mapped(segments, ns, relocs[i].target, 8) || relocs[i].kind > 2 ||
            (relocs[i].kind && relocs[i].value >= import_count) ||
            (relocs[i].kind != 2 && relocs[i].addend) || relocs[i].addend >= page_size) fail("bad relocation");
    }
    for (uint64_t m=0;m<module_count;++m)
        if (!mapped(segments,ns,modules[m].init,1) || (modules[m].tls_module && !mapped(segments,ns,modules[m].tls_address,modules[m].tls_memsz)))
            fail("unmapped module metadata");
    if (module_count && !mapped(segments,ns,procparam,64)) fail("unmapped procparam");
    for (uint64_t i=0;i<import_count;++i) {
        if (!bindings[i]) continue;
        if (!mapped(segments,ns,bindings[i],1)) fail("unmapped native export");
        if (binding_kinds[i]==1) {
            int executable=0;
            for (uint64_t s=0;s<ns;++s)
                if ((segments[s].flags&1) && bindings[i]>=segments[s].address &&
                    bindings[i]-segments[s].address<segments[s].size) executable=1;
            if (!executable) fail("native function is not executable");
        }
    }
    isa_table = (isa_sets || red_zone_on) && isa_file ? isa_table_load(isa_file) : NULL;
    if (!isa_table && cpu_missing_sets) { printf("STOP: this CPU lacks %s and no rewrite table matches the image\n", missing); return 20; }
    /* The stubs follow the image in the same low mapping (rel32 jmps reach them): the emulation
     * stubs, then the red-zone stub code at the offset scripts/red_zone.py encoded it for. */
    size_t stub_area = isa_table ? round_page(isa_stub_area_size(isa_table)) : 0;
    size_t red_zone_area = 0;
    if (red_zone_on) {
        if (!isa_table || !isa_table->rz) printf("Red zone: protection unavailable (no red-zone section in the rewrite table)\n");
        else if (isa_table->rz_code_offset != round_page(size) + stub_area) printf("Red zone: protection unavailable (stub offset does not match this page size)\n");
        else red_zone_area = round_page(isa_red_zone_code_size(isa_table));
        if (!red_zone_area) red_zone_on = 0;
    }
    image = allocate(round_page(size) + stub_area + red_zone_area);
    unsigned char *stubs = image + round_page(size);
#ifndef _WIN32
    guest_code_end = (uintptr_t)image + round_page(size) + stub_area + red_zone_area;
#endif
    if (fread(image, 1, size, f) != size || fgetc(f) != EOF) fail("incorrect memory image size");
    fclose(f);
    if (isa_table && isa_table_matches(isa_table, image, size)) {
        if (cpu_missing_sets) {
            printf("STOP: this CPU lacks %s and no rewrite table matches the image\n", missing);
            return 20;
        }
        printf("Red zone: protection unavailable (the rewrite table is for another image)\n");
        isa_table = NULL;
        red_zone_on = 0;
    }
    if (!cpu_only) require_game_code(segments, ns);   /* before the window: the box stays in front */
    if (!cpu_only) {
        char title[128]="The Last Guardian", serial[16]="UNKNOWN";
        const char *sfo=app0 ? app0 : ".";
        uint32_t attributes=0;
        sfo_value(sfo,"TITLE",title,sizeof(title),NULL);
        sfo_value(sfo,"TITLE_ID",serial,sizeof(serial),NULL);
        sfo_value(sfo,"ATTRIBUTE",NULL,0,&attributes);
        uint64_t sdk=0;
        if (procparam) memcpy(&sdk,image+procparam+16,8); /* procparam: size, magic, count, sdk_version */
        TlgGpuConfig gpu={title,serial,user_dir ? user_dir : "user",(uint32_t)sdk,attributes,1920,1080};
        gpu_enabled=1; /* page tracking starts while the rasterizer registers guest memory */
        if (tlggpu_init(&gpu)) fail("GPU initialization failed");
        printf("GPU: window and Vulkan presenter ready; SDK 0x%08x, %u HLE symbols\n",(unsigned)sdk,tlggpu_symbol_count());
    }
    unsigned char *traps = allocate(round_page((import_count + 1) * 32));
    unsigned char *data_traps = allocate((import_count + 1) * page_size);
    protect(data_traps, (import_count + 1) * page_size, 0);
    for (uint64_t i = 0; i < import_count; ++i) {
        unsigned char *t = traps + i * 32;
        /* SysV: mov edi, index; movabs rax, handler; jmp rax. No fake return values. */
        uint32_t index = (uint32_t)i;
        uintptr_t handler = (uintptr_t)unresolved;
        t[0] = 0x48; t[1] = 0x89; t[2] = 0xfe; /* mov rsi,rdi: preserve arg0 */
        t[3] = 0xbf; memcpy(t + 4, &index, 4);
        t[8] = 0x48; t[9] = 0xb8; memcpy(t + 10, &handler, 8);
        t[18] = 0xff; t[19] = 0xe0;
    }
    const char *import_trace = getenv("TLG_IMPORT_TRACE");
    if (import_trace && *import_trace) {
        trace_limit = atoi(import_trace) > 0 ? (uint32_t)atoi(import_trace) : 50;
        trace_stubs = allocate(round_page((import_count + 1) * TRACE_STUB_SIZE));
        trace_made = calloc(import_count + 1, sizeof(*trace_made));
        trace_counts = calloc(import_count + 1, sizeof(*trace_counts));
        if (!trace_made || !trace_counts) fail("allocation failed");
    }
    for (uint64_t i = 0; i < nr; ++i) {
        uintptr_t value = relocs[i].kind == 2 ? (uintptr_t)(data_traps + page_size * relocs[i].value + relocs[i].addend)
                        : relocs[i].kind == 1 ? (uintptr_t)(traps + 32 * relocs[i].value)
                        : (uintptr_t)image + relocs[i].value;
        if (relocs[i].kind) {
            uintptr_t resolved = runtime_resolve(names[relocs[i].value], relocs[i].kind == 2);
            if (resolved) {
                value = resolved + relocs[i].addend;
                if (trace_stubs && relocs[i].kind == 1 && !relocs[i].addend) value = trace_stub(relocs[i].value, resolved);
            } else if (native_libc && bindings[relocs[i].value]) {
                uint64_t address=bindings[relocs[i].value];
                if (binding_kinds[relocs[i].value]!=relocs[i].kind || !mapped(segments,ns,address,relocs[i].addend+1)) fail("native export kind/range mismatch");
                value=(uintptr_t)image+address+relocs[i].addend;
                if (relocs[i].kind==1 && !relocs[i].addend) value=runtime_ngs2_trace_bind(names[relocs[i].value],value);
            }
        }
        memcpy(image + relocs[i].target, &value, 8);
    }
    if (check_imports) {
        /* Lists every import the game would stop at, without running it (needs the GPU
         * library: without --cpu-only its symbols are registered above). */
        unsigned char *checked=calloc(import_count ? import_count : 1,1);
        if (!checked) fail("allocation failed");
        uint64_t missing=0;
        for (uint64_t i=0;i<nr;++i) {
            uint64_t index=relocs[i].value;
            if (!relocs[i].kind || checked[index]) continue;
            checked[index]=1;
            if (runtime_resolve(names[index],relocs[i].kind==2) || (native_libc && bindings[index])) continue;
            printf("MISSING: %s (%s)\n",names[index],runtime_import_name(names[index]));
            ++missing;
        }
        printf("Imports: %" PRIu64 " missing\n",missing);
        fflush(NULL);
        _exit(missing ? 1 : 0); /* no destructors: GPU threads are running */
    }
    if (patch_file) apply_patches(patch_file, segments, ns, relocs, nr);
    if (gpu_enabled) install_lua_hook(segments, ns);
    if (gpu_enabled) install_input_timing(segments, ns);
    if (gpu_enabled) install_bind_guard(segments, ns);
    install_async_guard(segments, ns);
    install_async_guard_more(segments, ns);
    if (gpu_enabled) install_reinit_lock(segments, ns);
    if (gpu_enabled) install_trico_guard(segments, ns);
    install_height_pull_fix(segments, ns);
    if (gpu_enabled) install_pc_door(segments, ns);
    if (gpu_enabled) install_pause_quit(segments, ns);
    if (gpu_enabled) install_title_quit(segments, ns);
    if (gpu_enabled) install_slowmo_step(segments, ns);
    if (gpu_enabled) install_frame_cut(segments, ns);
    if (gpu_enabled) install_async_check(segments, ns);   /* after the camera cut hook: it may share the kick entry */
    if (gpu_enabled) install_mouse_camera(segments, ns);
#ifdef _WIN32
    printf("Guest TCB loads redirected to the TEB TLS slot: %" PRIu64 "\n", patch_tcb_loads(segments, ns));
#endif
    if (isa_table) {
        isa_table->protect_red_zone = red_zone_on;
        IsaReport r = isa_rewrite_apply(isa_table, image, stubs, isa_sets);
        if (r.unsupported_needed) {
            printf("STOP: this CPU lacks %s and %u sites use encodings the rewrite cannot emulate\n", missing, r.unsupported_needed);
            fflush(NULL);
            _exit(20); /* no destructors: GPU threads are running */
        }
        if (forced) printf("ISA: forced rewrite of %u sites (TLG_ISA_REWRITE=%s; %u jmp, %u relocated, %u int3), %u skipped\n",
                           r.rewritten, policy, r.jmp, r.relocated, r.int3, r.skipped);
        else if (isa_sets) printf("ISA: CPU lacks %s: %u sites rewritten (%u jmp, %u relocated, %u int3), %u skipped\n",
                                  missing, r.rewritten, r.jmp, r.relocated, r.int3, r.skipped);
        if (red_zone_on) {
            const uint32_t *st = isa_table->rz_stats;   /* scripts/red_zone.py STATS_FIELDS */
            IsaRedZoneReport z = isa_red_zone_apply(isa_table, image, stubs + stub_area);
            printf("Red zone: %u instructions protected in %u patches (%u short-jump relays), %u patches skipped; "
                   "%u red-zone functions of %u (%u conservative); not protected: %u use rsp, %u control flow, "
                   "%u unrelocatable\n",
                   z.protected_instructions, z.groups, z.short_relays, z.skipped, st[1], st[0], st[2], st[7], st[8],
                   st[10]);
            if (r.int3) printf("Red zone: %u int3 ISA sites trap through the exception handler (not protected)\n", r.int3);
        }
        runtime_set_report_hook(isa_report_hook);
        protect(stubs, stub_area + red_zone_area, 5);
    }
    protect(traps, round_page((import_count + 1) * 32), 5);
    if (trace_stubs) protect(trace_stubs, round_page((import_count + 1) * TRACE_STUB_SIZE), 5);
    protect(image, round_page(size), 0);
    int executable_entry = 0;
    for (uint64_t i = 0; i < ns; ++i) {
        protect(image + segments[i].address, round_page(segments[i].size), (unsigned)segments[i].flags);
        if ((segments[i].flags & 1) && entry >= segments[i].address && entry - segments[i].address < segments[i].size)
            executable_entry = 1;
    }
    if (!executable_entry) fail("entry is not executable");
    printf("Mapped %" PRIu64 " bytes, %" PRIu64 " segments; applied %" PRIu64 " relocations\n", size, ns, nr);
    if (native_libc) {
        for (uint64_t m=0;m<module_count;++m) {
            int init_executable=0;
            for (uint64_t i=0;i<ns;++i)
                if ((segments[i].flags&1) && modules[m].init>=segments[i].address && modules[m].init-segments[i].address<segments[i].size) init_executable=1;
            if (!init_executable) fail("module init is not executable");
            if (modules[m].tls_module)
                runtime_set_module_tls(modules[m].tls_module,image+modules[m].tls_address,modules[m].tls_filesz,modules[m].tls_memsz);
        }
        runtime_set_main_tls(image+main_tls[0],main_tls[1],main_tls[2],main_tls[3]);
        runtime_thread_attach_main();
        runtime_set_procparam(image+procparam);
        /* Dependencies start in link order (libc first), as the PS4 dynamic linker does. */
        for (uint64_t m=0;m<module_count;++m) {
            printf("Starting linked module %" PRIu64 " at image offset 0x%" PRIx64 "; native bindings=%" PRIu64 "\n",m,modules[m].init,nb);
            typedef int (ABI *ModuleInit)(uint64_t,void *,void *);
            int result=((ModuleInit)(image+modules[m].init))(0,NULL,NULL);
            printf("Module %" PRIu64 " initializer returned %d\n",m,result);
            if (result) fail("module initializer failed");
        }
    }
    {   /* TLG_FREEZE_REPORT_SECONDS (default 10, 0 = off): no new frame for that long writes
         * every thread's wait, RIP and frames to the log (runtime_freeze.c). Needs the GPU. */
        const char *freeze = getenv("TLG_FREEZE_REPORT_SECONDS");
        unsigned seconds = freeze && *freeze ? (unsigned)strtoul(freeze, NULL, 10) : 10;
        runtime_freeze_start((uintptr_t)image, round_page(size) + stub_area + red_zone_area, gpu_enabled ? seconds : 0);
    }
    printf("Entering original x86-64 code at guest offset 0x%" PRIx64 "\n", entry);
    entered_game=1;
    struct { uint64_t argc; const char *argv[2]; } params = {1, {"/app0/eboot.bin", NULL}};
#ifdef _WIN32
    typedef void (ABI *Entry)(void *, void (ABI *)(void));
    ((Entry)(image + entry))(&params, guest_exit);
#else
    /* The guest main thread runs on a stack below 1 TiB like PS4 stacks. */
    enum { MAIN_STACK=8*1024*1024 };
    unsigned char *stack=runtime_low_map(MAIN_STACK,PROT_READ|PROT_WRITE);
    if (!stack) fail("cannot allocate guest main stack");
    clobber_thread_init();
    enter_on_stack(image+entry,&params,(void *)guest_exit,stack+MAIN_STACK-64);
#endif
    fail("entry unexpectedly returned");
}
