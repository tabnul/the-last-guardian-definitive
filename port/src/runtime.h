#ifndef TLG_RUNTIME_H
#define TLG_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
/* Detailed log mode (TLG_VERBOSE_LOG=1/2): 0 off, else the level. Read once per file; the extra
 * logging of the runtime files is guarded by it, so it costs one test when off. */
static inline int runtime_verbose(void) {
    static int level=-1;
    if (level<0) { const char *e=getenv("TLG_VERBOSE_LOG"); level=e ? atoi(e) : 0; if (level<0) level=0; }
    return level;
}
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in tlg_longjmp
 * (gpu/shim/tlg_toggles.h uses the same buffer type). */
typedef tlg_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) tlg_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (probe.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* Restarts the game (in-game settings menu, render resolution change). */
void runtime_restart(void);
#define ABI __attribute__((sysv_abi))
typedef void (ABI *GuestCallback)(void);
void runtime_start(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
void runtime_report(void);
/* Called at the end of runtime_report (the loader adds its own counters). */
void runtime_set_report_hook(void (*hook)(void));
/* Called by every guest thread the runtime creates, before its entry (test hooks). */
void runtime_set_thread_start_hook(void (*hook)(void));
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
/* VKB: the frame timeline capture's guest waits and signals (F9 frame profiler, F8 stall profiler; from the old port). The GPU library sets
 * them at start (tlggpu_init); unset, nothing is recorded. wait_end: kind/object/name of the outermost wait, caller = the guest call site.
 * signal kind: 5 condition variable signal, 6 broadcast, 7 semaphore post. */
typedef struct RuntimeTimelineHooks {
    void (*wait_begin)(void);
    void (*wait_end)(const char *kind, const void *object, const char *name, uintptr_t caller);
    void (*signal)(int kind, const void *object);
} RuntimeTimelineHooks;
void runtime_set_timeline_hooks(const RuntimeTimelineHooks *hooks);
extern RuntimeTimelineHooks runtime_timeline;
/* VKB: the game image, for TLG_AUTO_START (the pad reads the title menu state) */
void runtime_pad_set_image(uintptr_t image, uint64_t size);
/* VKB: the backing view's window of a guest range (the engine-to-Vulkan backend's host import) */
int runtime_memory_backing_window(uintptr_t address, uint64_t size, void **base, uint64_t *offset, uint64_t *section_bytes);
/* VKB GPU pool (Linux, TLG_VKB_GPU_POOL): a provider returns a file (dma-buf) of `bytes` bytes of GPU memory that the runtime maps
 * where its memfd holds the physical range [phys, phys + bytes) otherwise, or -1. Accepted (0) only before the pool exists. Not on Windows.
 * whole=1: one part for the whole pool, made with the pool (the way before). whole=0: one part per direct allocation, made at the
 * allocation's first mapping when that mapping gives the GPU access; memory the game maps for the CPU only stays in the memfd, where
 * only the pages the game touches take memory. */
typedef int (*RuntimePoolProvider)(uint64_t bytes, uint64_t phys);
int runtime_memory_set_pool_provider(RuntimePoolProvider provider, int whole);
/* 1 when the pool is GPU memory or may get GPU parts (execute is then dropped on guest mappings); *exec_dropped: guest requests for execute permission that were dropped */
int runtime_memory_pool_is_gpu(uint64_t *exec_dropped);
/* GPU parts mode: mappings that ask for GPU access to memory that is not GPU memory (first mapped for the CPU only, or flexible
 * memory): the GPU cannot read it in place. *gpu_bytes: the GPU parts' bytes. */
uint64_t runtime_memory_gpu_refused(uint64_t *gpu_bytes);
/* Linux: RAM held by the game memory file (pages counted once) and its size (*file_bytes), in bytes; -1 when not known. */
int64_t runtime_memory_pool_ram(uint64_t *file_bytes);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
void **runtime_application_heap_api(void);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
int32_t *runtime_errno(void);
uintptr_t runtime_sema_resolve(const char *name);
void runtime_sema_report(void);
unsigned runtime_sema_waiters(uint32_t id);
int32_t runtime_sema_signal(uint32_t id, int32_t count);
/* How the game's threads wait, set live by the GPU library (/test_delay). No setting changes what a wait or a lock means, only whether the thread stays awake first and how it sleeps. */
enum {
    RUNTIME_WAIT_SPIN,        /* every semaphore: TSC cycles awake before it sleeps (bit 63: only the game's "main" thread) */
    RUNTIME_WAIT_SPIN_HAVOK,  /* the physics threads' semaphores (hkSemaphore): TSC cycles awake */
    RUNTIME_WAIT_SPIN_MUTEX,  /* a taken mutex: looks at it (one pause each) before the thread sleeps */
    RUNTIME_WAIT_DIRECT_SEMA, /* a semaphore's waiter sleeps on its own word (as TLG_DIRECT_WAIT=1, semaphores only); each waiter by itself, so it may change at any time */
    RUNTIME_WAIT_SETTINGS
};
extern volatile uint64_t runtime_wait_settings[RUNTIME_WAIT_SETTINGS];
void runtime_sema_test_hooks(void (**meters_fn)(uint64_t *, int), volatile uint64_t **spin);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
/* libSceNgs2 (runtime_ngs2.c): the port's own mixer. */
uintptr_t runtime_ngs2_resolve(const char *name);
void *runtime_ngs2_function(const char *symbol);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
uintptr_t runtime_kernel_resolve(const char *name);
uintptr_t runtime_file_resolve(const char *name);
uintptr_t runtime_services_resolve(const char *name);
uintptr_t runtime_tlg_resolve(const char *name);
void runtime_file_report(void);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
int runtime_file_is_archive_name(const char *path); /* game image chosen by a .zar name */
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
int64_t runtime_file_write(int fd, const void *buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int64_t runtime_file_stat(const char *path, void *guest_stat);
int64_t runtime_file_fstat(int fd, void *guest_stat);
int64_t runtime_file_getdents(int fd, char *buffer, uint64_t size, int64_t *base);
void runtime_thread_keys_cleanup(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
void *runtime_texture_window(size_t *size);
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_ajm_resolve(const char *name);
void runtime_ajm_report(void);
/* AjmDecMp3ParseFrame (guest layout). */
typedef struct {
    uint64_t frame_size;
    uint32_t num_channels, samples_per_channel, bitrate, sample_rate, encoder_delay, num_frames, total_samples, ofl_type;
} Mp3Frame;
typedef struct Mp3Decoder Mp3Decoder;
int runtime_mp3_parse(const unsigned char *data, uint32_t size, int parse_ofl, int layer3_only, Mp3Frame *frame);
Mp3Decoder *runtime_mp3_open(void);
void runtime_mp3_close(Mp3Decoder *decoder);
void runtime_mp3_reset(Mp3Decoder *decoder);
int runtime_mp3_decode(Mp3Decoder *decoder, const unsigned char *data, int size, float *pcm, int max_samples, int *channels);
uintptr_t runtime_videodec_resolve(const char *name);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
uintptr_t runtime_rtc_resolve(const char *name);
const char *runtime_file_user_dir(void);
void runtime_savedata_configure(const char *title);
uintptr_t runtime_savedata_resolve(const char *name);
void runtime_savedata_report(void);
/* OrbisSaveDataParam (1328 bytes) of a save directory of the current title. */
#define RUNTIME_SAVE_PARAM_SIZE 1328
int runtime_savedata_param(int32_t user, const char *dir, void *param);
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size);
uint64_t runtime_savedata_size(int32_t user, const char *dir); /* bytes on disk, 0 unknown */
void runtime_thread_attach_host(const char *name);

/* Freeze report (runtime_freeze.c). Each thread keeps what it is blocked on in a wait slot:
 * the runtime's blocking calls mark it before they block and clear it after (a few stores).
 * Two levels are kept, so a GPU readback inside a file read shows both. */
#define RUNTIME_WAIT_LEVELS 2
typedef struct RuntimeWaitLevel {
    const char *kind;           /* static text ("mutex", "semaphore", ...); NULL: none */
    const void *object;         /* handle or address of what is waited on */
    const void *const *owner;   /* where the holder's thread record is kept (mutexes), or NULL */
    uintptr_t frame;            /* frame of the guest-called import: [frame] guest rbp, [frame+8] return */
    uint64_t since_ms;          /* runtime_wait_now_ms() when the wait started */
    char name[48];              /* object name (tail of long ones) */
} RuntimeWaitLevel;
typedef struct RuntimeWait {
    unsigned depth;             /* nesting; levels past RUNTIME_WAIT_LEVELS are only counted */
    uint32_t generation;        /* changes on every begin/end: readers detect a torn copy */
    /* TLG_WAIT_STATS=1 only (0 otherwise): what this thread spent blocked in marked waits, so a
     * stutter can be attributed to a thread and to the object it waited for. The outermost wait
     * is the one that counts (nested ones are inside it). */
    uint64_t wait_start_ns;     /* start of the outermost wait in progress (0: none counted) */
    uint64_t wait_ns;           /* summed time blocked */
    uint64_t wait_max_ns;       /* the longest single wait */
    uint64_t wait_max_end_ms;   /* runtime_wait_now_ms() when that wait ended */
    uint32_t wait_count;        /* marked waits counted */
    const char *wait_max_kind;  /* static text of the longest wait (NULL: none yet) */
    char wait_max_name[48];     /* its object name, if any */
    RuntimeWaitLevel level[RUNTIME_WAIT_LEVELS];
} RuntimeWait;
/* Frame of the calling (guest-called) function, for runtime_wait_begin. Use it in the ABI
 * entry itself: there [frame+8] is the guest call site and [frame] the guest frame chain. */
#define RUNTIME_GUEST_FRAME() ((uintptr_t)__builtin_frame_address(0))
uint64_t runtime_wait_now_ms(void);
/* The calling thread's slot: its guest thread record, else a host slot (NULL when all are taken). */
RuntimeWait *runtime_wait_slot(void);
void runtime_wait_slot_begin(RuntimeWait *w, const char *kind, const void *object, const char *name,
                             const void *const *owner, uintptr_t frame, uint64_t now_ms);
void runtime_wait_slot_end(RuntimeWait *w);
void runtime_wait_begin(const char *kind, const void *object, const char *name,
                        const void *const *owner, uintptr_t frame);
void runtime_wait_end(void);
/* Consistent copy of a slot another thread may be changing (0: it kept changing). */
int runtime_wait_copy(const RuntimeWait *from, RuntimeWait *to);
/* Thread record of the calling guest (or attached host) thread, NULL on other threads. */
void *runtime_thread_self(void);
typedef struct RuntimeThreadInfo {
    const void *record;         /* guest thread record (compare with a mutex owner); NULL: host slot */
    uint64_t os_tid;            /* gettid() / GetCurrentThreadId() */
    char name[32];
    int finished;
    RuntimeWait wait;
} RuntimeThreadInfo;
/* Guest threads and host wait slots; returns how many were written (at most max). */
size_t runtime_thread_snapshot(RuntimeThreadInfo *out, size_t max);
/* VKB: OS thread id and full guest name of every guest (or attached host) thread record, for the frame timeline's thread names (the OS name holds
 * 15 characters, and a thread renamed by another thread or the main thread has none). Returns how many were written (at most max). */
size_t runtime_thread_names(uint64_t *os_tids, char (*names)[32], size_t max);
const char *runtime_thread_current_name(void);
/* One line: "waiting on mutex 'name' 0x... for 1234 ms, held by 'Main'" ("running" without a
 * wait). threads/count resolve owners to names. */
void runtime_freeze_describe_wait(char *out, size_t size, const RuntimeWait *wait, uint64_t now_ms,
                                  const RuntimeThreadInfo *threads, size_t count);
/* Monitor state machine: called with the frames shown so far; returns 1 when a report is due
 * (once per freeze), 2 when frames resumed after a report, else 0. */
typedef struct FreezeMonitor {
    uint64_t seconds;           /* report after this long without a new frame (0: never) */
    uint64_t last_frames, last_change_ms;
    uint64_t freeze_ms;         /* after a 2: how long the frames had stopped */
    int reported;
} FreezeMonitor;
int runtime_freeze_step(FreezeMonitor *m, uint64_t frames, uint64_t now_ms);
/* Guest image range (guest offsets in the report) and the monitor thread (seconds 0: none). */
void runtime_freeze_start(uintptr_t image, uint64_t image_size, unsigned seconds);
/* Writes a report now (every thread: name, wait, RIP and frame chain) to out. */
void runtime_freeze_report(FILE *out, const char *head);
#endif
