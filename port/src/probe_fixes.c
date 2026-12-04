/* Game fixes: hooks and byte patches in the loaded eboot (CUSA03745 v01.00), each switched by
 * its TLG_* setting (docs/switches.md). The loader (probe.c) calls the install_* functions after
 * relocation. */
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

#include "probe_internal.h"

/* HavokScript loadbuffer (0xe7e430, CUSA03745 v01.00): its three callers (file dofile,
 * loadstring, one more) go through the shim, which may log a chunk, append to it or swap it
 * for generated code (gpu/shim/tlg_lua.cpp). */
extern ABI int tlg_lua_load(void *L, void *options, const char *buffer, uint64_t size,
                            const char *name);
extern void tlg_lua_status(uintptr_t original);
void install_lua_hook(Segment *segments, uint64_t count) {
    static const uint64_t calls[] = {0xd4fe8e, 0xe7e37f, 0xec24bc};
    const uint64_t target = 0xe7e430;
    for (unsigned i = 0; i < 3; ++i) {
        int32_t relative;
        if (!mapped(segments, count, calls[i], 5) || image[calls[i]] != 0xe8) goto mismatch;
        memcpy(&relative, image + calls[i] + 1, 4);
        if (calls[i] + 5 + (int64_t)relative != target) goto mismatch;
    }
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
void install_input_timing(Segment *segments, uint64_t count) {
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
void install_bind_guard(Segment *segments, uint64_t count) {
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
static const char *const async_guard_sites[5] = {"0xc4cdc4", "0xc4d62f", "0xc4d8a9", "0xc4a3b5", "0xc4afc5"};
static int64_t async_guard_skips[5];
/* async guard detail (log only, no behaviour change): what a skip note shows, to tell a pool freed a few frames
 * before (area unload, reload, mission change) from compute results that arrive late. Every stub
 * pushes the game's registers in this order before it calls the note; rsp is the game's rsp at
 * the site. Where each site keeps its record (read from the game code at the five sites):
 *   0 0xc4cdc4: table rcx, index rax, pool list [rbp-0x520], record r12+r14 (0x90 bytes, index at +0x80)
 *   1 0xc4d62f: table rax, index rcx, pool list rdx, record rbx + 40 * ([rbp-0x550])[r13] (index at +0x24)
 *   2 0xc4d8a9: table rdx, index rax, pool list [rbp-0x4f8], record r12 (0x30 bytes, index at +0x28)
 *   3 0xc4a3b5: table rdx, index [rsp+0xa0], pool list [rsp+0xc0]; a walk over every pool, no record
 *   4 0xc4afc5: table rcx, index rax, pool list [rsp+0x98]; a walk over every pool, no record
 * A pool list is {table, 32-bit count}. Every read goes through async_guard_peek, which cannot fault:
 * a wrong guess here costs a line that says "unreadable", never the game. */
struct async_guard_regs { uint64_t rax, rcx, rdx, rbx, rbp, r12, r13, r14; };
static int async_guard_detail = 1;   /* TLG_ASYNC_GUARD_DETAIL=0: only the "skipped" line, as before */
void tlg_compute_state(char *out, size_t size);   /* liverpool.cpp: slowest compute times, open work */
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
    if (site >= 5) return;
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
void install_async_guard(Segment *segments, uint64_t count) {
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
void install_async_guard_more(Segment *segments, uint64_t count) {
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
    if ((size_t)(p - stub) > page_size) fail("async guard: stub too large");
    int32_t relative[3];
    for (unsigned i = 0; i < 3; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)entry[i] - (int64_t)(uintptr_t)(image + site[i].at + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Async guard: extra lookups unavailable (outside relative-jump range)\n");
            return;
        }
        relative[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    for (unsigned i = 0; i < 3; ++i) {
        image[site[i].at] = 0xe9;
        memcpy(image + site[i].at + 1, &relative[i], 4);
        memset(image + site[i].at + 5, 0x90, site[i].length - 5u);
    }
    printf("Async guard: ready (3 more pool lookups, #93%s)\n", guard_mode == 2 ? ", TEST: skipping every record" : "");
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
void install_reinit_lock(Segment *segments, uint64_t count) {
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
void install_trico_guard(Segment *segments, uint64_t count) {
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
void install_height_pull_fix(Segment *segments, uint64_t count) {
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

void install_slowmo_step(Segment *segments, uint64_t count) {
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
