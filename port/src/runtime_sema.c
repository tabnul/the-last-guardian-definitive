/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order.
 *
 * Fast mode (issue #41, reported by @thearturord; on by default, TLG_SEMA_FAST=0 turns it off, read once): every semaphore has its own lock and is found by its ID in a table without a lock; a blocking wait
 * uses its thread's condition variable (made once per thread) and reads no environment variable. Without it, one lock serves every
 * semaphore and each call searches the list of all of them (about 25 ms per frame of game thread time waiting for that lock).
 * Direct mode (TLG_DIRECT_WAIT=1, fast mode only; see runtime_word.h): a waiter sleeps on its own `done` word, without a condition variable, and does not take the semaphore's lock again
 * when it was signalled. A signal stores `done` under the lock and wakes after the unlock, so the woken thread never runs into a lock the signaller still holds. The semaphore's own lock
 * stays a pthread mutex: with that, nobody but callers of the same semaphore meet on it. Order of the waiters, counts, error codes and timeouts are the same code as before.
 * Measured 2026-11-14 on s14_CondorClash ch_020: +3% on an RX 9060 XT, +4.8% on a 5090 PC limited to 4 cores at half clock. A deleted semaphore's memory is kept in the fast mode (a thread that found it just before the delete still locks it). */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_word.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
/* Profiler hooks of the original fix (issue #41): the profiler is not in this build, so they do nothing. */
#define OS_PROF(var,name) void *var=NULL
static inline void *tlggpu_prof_site(const char *n,int g) { (void)n; (void)g; return NULL; }
static inline void *tlggpu_prof_enter(void *s) { return s; }
static inline void tlggpu_prof_leave(void *p) { (void)p; }
typedef struct Waiter {
    int32_t need, result;
    uint32_t done; /* direct mode: the word the waiter sleeps on; written last */
    pthread_cond_t event;  /* the slow path's condition variable, made for this wait */
    pthread_cond_t *wake;  /* the condition variable a signal wakes (&event, or the waiting thread's own in the fast path); NULL: direct mode */
    uint64_t signaled_tsc; /* K4 meters: when a signal handed this waiter its count */
    struct Waiter *next;
} Waiter;
typedef struct Sema {
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;
    int deleted;
    int havok; /* one of the physics threads' own (hkSemaphore) */
    char name[32];
    Waiter *first;
    struct Sema *next;
    pthread_mutex_t mu; /* TLG_SEMA_FAST: guards count, waiters and deleted of this semaphore */
} Sema;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static Sema *registry;
static uint32_t next_id=1;
static size_t created, deleted, acquired, signaled, timed_out;
/* K4 hand-off test (design review 2026-12-01, fast path only): meters in TSC cycles, and a spin before a wait blocks (runtime.h, RUNTIME_WAIT_*). */
volatile uint64_t runtime_wait_settings[RUNTIME_WAIT_SETTINGS];
enum { M_SIGNALS, M_SIGNAL_CYCLES, M_WAKES, M_BLOCKS, M_BLOCK_CYCLES, M_WAKE_LATENCY_CYCLES, M_SPIN_HITS, M_SPIN_CYCLES, M_WAITS, M_COUNT };
static uint64_t meters[M_COUNT];
static void meter(int i,uint64_t v) { __atomic_add_fetch(&meters[i],v,__ATOMIC_RELAXED); }
static void sema_meters(uint64_t *out,int n) { for (int i=0;i<n && i<M_COUNT;++i) out[i]=__atomic_load_n(&meters[i],__ATOMIC_RELAXED); }
static Sema *find(uint32_t id) {
    for (Sema *s=registry;s;s=s->next) if (s->id==id) return s;
    return NULL;
}
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: semaphore host error %d\n",e); exit(21); }
}
/* Waits use this clock for their deadlines. winpthreads condition variables accept only
 * CLOCK_REALTIME (pthread_condattr_setclock(CLOCK_MONOTONIC) fails with EINVAL). */
#ifdef _WIN32
#define WAIT_CLOCK CLOCK_REALTIME
#else
#define WAIT_CLOCK CLOCK_MONOTONIC
#endif
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static int fast_mode(void) {
    static int mode=-1;
    int m=__atomic_load_n(&mode,__ATOMIC_RELAXED);
    if (m<0) {
        const char *e=getenv("TLG_SEMA_FAST");
        m=!(e && *e=='0');
        __atomic_store_n(&mode,m,__ATOMIC_RELAXED);
    }
    return m;
}
static int trace_waits(void) {
    static int trace=-1;
    int t=__atomic_load_n(&trace,__ATOMIC_RELAXED);
    if (t<0) { t=getenv("TLG_TRACE_SEMA")!=NULL; __atomic_store_n(&trace,t,__ATOMIC_RELAXED); }
    return t;
}
/* The fast path's table: IDs 1 to TABLE_PAGES*TABLE_PAGE-1 in pages made on demand under `lock` and never freed; a slot holds the
 * semaphore while it exists. Higher IDs are looked up in the list under `lock` (the semaphore itself is never freed in the fast path). */
#define TABLE_PAGE 1024u
#define TABLE_PAGES 1024u
static Sema **table[TABLE_PAGES];
static Sema *lookup_fast(uint32_t id) {
    if (id<TABLE_PAGE*TABLE_PAGES) {
        Sema **page=__atomic_load_n(&table[id/TABLE_PAGE],__ATOMIC_ACQUIRE);
        return page ? __atomic_load_n(&page[id%TABLE_PAGE],__ATOMIC_ACQUIRE) : NULL;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    pthread_mutex_unlock(&lock);
    return s;
}
/* under `lock` */
static void publish_fast(uint32_t id,Sema *s) {
    if (id>=TABLE_PAGE*TABLE_PAGES) return;
    Sema **page=table[id/TABLE_PAGE];
    if (!page) {
        page=calloc(TABLE_PAGE,sizeof(*page));
        if (!page) { fputs("STOP: semaphore table: out of memory\n",stderr); exit(21); }
        __atomic_store_n(&table[id/TABLE_PAGE],page,__ATOMIC_RELEASE);
    }
    __atomic_store_n(&page[id%TABLE_PAGE],s,__ATOMIC_RELEASE);
}
static pthread_cond_t *thread_wake(void) {
    static _Thread_local pthread_cond_t wake;
    static _Thread_local int made;
    if (!made) {
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(&wake,&attr));
        host_check(pthread_condattr_destroy(&attr));
        made=1;
    }
    return &wake;
}
static int32_t wait_count_fast(uint32_t id,int32_t need,uint32_t *timeout,int block,uintptr_t frame) {
    static void *wait_site,*poll_site;
    if (!wait_site) { poll_site=tlggpu_prof_site("os.sem_poll",1); wait_site=tlggpu_prof_site("os.sem_wait",1); }
    void *p_call=tlggpu_prof_enter(block ? wait_site : poll_site);
    Sema *s=lookup_fast(id);
    if (!s) { tlggpu_prof_leave(p_call); return ERR(3); }
    if (block) meter(M_WAITS,1);
    uint64_t spin=block ? __atomic_load_n(&runtime_wait_settings[RUNTIME_WAIT_SPIN],__ATOMIC_RELAXED) : 0;
    if (spin>>63) { /* K8: bit 63 = only the game's "main" thread spins (the engine's task manager) */
        static _Thread_local int is_main=-1;
        if (is_main<0) {
            is_main=!strcmp(runtime_thread_current_name(),"main"); /* the guest name (runtime_thread_attach_main) */
        }
        spin=is_main ? spin&~(UINT64_C(1)<<63) : 0;
    }
    if (block && s->havok) { /* Havok's threads fall asleep between two parts of a step, tens of microseconds long: awake for that long is cheaper than a sleep and a wake-up */
        const uint64_t own=__atomic_load_n(&runtime_wait_settings[RUNTIME_WAIT_SPIN_HAVOK],__ATOMIC_RELAXED);
        if (own>spin) spin=own;
    }
    if (spin && __atomic_load_n(&s->count,__ATOMIC_RELAXED)<need) { /* K4: spin on the count before taking the lock and maybe sleeping */
        const uint64_t t0=__rdtsc(), end=t0+spin;
        int hit=0;
        while (__rdtsc()<end) {
            if (__atomic_load_n(&s->count,__ATOMIC_RELAXED)>=need) { hit=1; break; }
            _mm_pause();
        }
        meter(M_SPIN_CYCLES,__rdtsc()-t0);
        if (hit) meter(M_SPIN_HITS,1);
    }
    OS_PROF(p_lock,"os.sem_lock_own (the semaphore's own lock, TLG_SEMA_FAST)");
    pthread_mutex_lock(&s->mu);
    tlggpu_prof_leave(p_lock);
    int held=1; /* direct mode: a waiter that slept comes back without s->mu */
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; __atomic_add_fetch(&acquired,1,__ATOMIC_RELAXED); }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) { result=ERR(60); __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED); }
    else {
        if (trace_waits()) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count);
        Waiter w={.need=need};
        const int direct=direct_wait() || __atomic_load_n(&runtime_wait_settings[RUNTIME_WAIT_DIRECT_SEMA],__ATOMIC_RELAXED);
        w.wake=direct ? NULL : thread_wake();
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        runtime_wait_begin(timeout ? "semaphore (timed)" : "semaphore",(const void *)(uintptr_t)id,s->name,NULL,frame);
        OS_PROF(p_blocked,"wait.os_sem_blocked (game thread: a kernel semaphore has no count)");
        const uint64_t blocked_at=__rdtsc();
        if (direct) {
            held=0;
            pthread_mutex_unlock(&s->mu);
            while (!__atomic_load_n(&w.done,__ATOMIC_ACQUIRE)) {
                int64_t left=-1;
                if (timeout) {
                    const uint64_t now=now_ns();
                    if (now>=deadline) { /* out of the list, unless a signal was faster (both look under the lock) */
                        pthread_mutex_lock(&s->mu);
                        if (!w.done) {
                            Waiter **p=&s->first;
                            while (*p!=&w) p=&(*p)->next;
                            *p=w.next; w.result=ERR(60); w.done=1; __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED);
                        }
                        pthread_mutex_unlock(&s->mu);
                        break;
                    }
                    left=(int64_t)(deadline-now);
                }
                word_wait(&w.done,0,left);
            }
        } else while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(w.wake,&s->mu,&end) : pthread_cond_wait(w.wake,&s->mu);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED);
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        tlggpu_prof_leave(p_blocked);
        {
            const uint64_t resumed=__rdtsc();
            meter(M_BLOCKS,1); meter(M_BLOCK_CYCLES,resumed-blocked_at);
            if (w.signaled_tsc && resumed>w.signaled_tsc) meter(M_WAKE_LATENCY_CYCLES,resumed-w.signaled_tsc);
        }
        runtime_wait_end();
        result=w.result;
        if (!result) __atomic_add_fetch(&acquired,1,__ATOMIC_RELAXED);
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
    }
    if (held) pthread_mutex_unlock(&s->mu);
    tlggpu_prof_leave(p_call);
    return result;
}
static ABI int32_t sem_create(uint32_t *out,const char *name,uint32_t attr,
                              int32_t initial,int32_t maximum,const void *options) {
    if (!out || !name || attr>2 || initial<0 || maximum<=0 || initial>maximum) return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n",stderr); exit(21); }
    Sema *s=calloc(1,sizeof(*s));
    if (!s) return ERR(12);
    pthread_mutex_lock(&lock);
    if (next_id==UINT32_MAX) { pthread_mutex_unlock(&lock); free(s); return ERR(28); }
    snprintf(s->name,sizeof(s->name),"%s",name);
    s->havok=!strcmp(name,"hkSemaphore");
    s->id=next_id++; s->attr=attr; s->count=s->initial=initial; s->maximum=maximum;
    host_check(pthread_mutex_init(&s->mu,NULL));
    s->next=registry; registry=s; *out=s->id; __atomic_add_fetch(&created,1,__ATOMIC_RELAXED);
    if (fast_mode()) publish_fast(s->id,s);
    printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",s->id,attr,initial,maximum);
    if (runtime_verbose()) printf("Verbose: semaphore id=%u name \"%s\" created (%zu so far)\n",s->id,s->name,created);
    pthread_mutex_unlock(&lock);
    return 0;
}
static int32_t wait_count(uint32_t id,int32_t need,uint32_t *timeout,int block,uintptr_t frame) {
    if (fast_mode()) return wait_count_fast(id,need,timeout,block,frame);
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; ++acquired; }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) {
        result=ERR(60); ++timed_out;
        if (runtime_verbose() && (timed_out<=64 || !(timed_out%1000))) fprintf(stderr,"Verbose: semaphore %u (%s) timed out at once (zero timeout), timeout #%zu\n",id,s->name,timed_out);
    }
    else {
        /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
           PS4 priority scheduler, host threads run at equal priority. */
        static int trace_sema=-1;
        static unsigned verbose_waits;
        if (trace_sema<0) trace_sema=getenv("TLG_TRACE_SEMA")!=NULL;
        /* Detailed log mode caps this trace at 2000 lines; TLG_TRACE_SEMA alone stays unlimited. */
        if (trace_sema && (!runtime_verbose() || ++verbose_waits<=2000)) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count); /* deadlock diagnosis */
        Waiter w={.need=need};
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(&w.event,&attr));
        host_check(pthread_condattr_destroy(&attr));
        w.wake=&w.event;
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++s->active;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        runtime_wait_begin(timeout ? "semaphore (timed)" : "semaphore",(const void *)(uintptr_t)id,s->name,NULL,frame);
        while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(&w.event,&lock,&end) : pthread_cond_wait(&w.event,&lock);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; ++timed_out;
                if (runtime_verbose() && (timed_out<=64 || !(timed_out%1000))) fprintf(stderr,"Verbose: semaphore %u (%s) wait timed out after %u us, timeout #%zu\n",id,s->name,timeout ? *timeout : 0,timed_out);
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        runtime_wait_end();
        result=w.result;
        if (!result) ++acquired;
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        host_check(pthread_cond_destroy(&w.event));
        if (!--s->active && s->deleted) free(s);
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t sem_wait(uint32_t id,int32_t need,uint32_t *timeout) { return wait_count(id,need,timeout,1,RUNTIME_GUEST_FRAME()); }
static ABI int32_t sem_poll(uint32_t id,int32_t need) { return wait_count(id,need,NULL,0,0); }
static int32_t signal_fast(uint32_t id,int32_t count) {
    const uint64_t t0=__rdtsc();
    Sema *s=lookup_fast(id);
    if (!s) return ERR(3);
    OS_PROF(p_lock,"os.sem_lock_own (the semaphore's own lock, TLG_SEMA_FAST)");
    pthread_mutex_lock(&s->mu);
    tlggpu_prof_leave(p_lock);
    int32_t result=0;
    uint32_t *woken[16]; /* direct mode: woken after the unlock */
    unsigned n=0;
    if (s->deleted) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; __atomic_add_fetch(&signaled,1,__ATOMIC_RELAXED);
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next;
            w->signaled_tsc=__rdtsc(); meter(M_WAKES,1);
            if (w->wake) {
                w->done=1;
                host_check(pthread_cond_signal(w->wake));
            } else { /* from this store on the waiter's record may be gone: only its address is used */
                uint32_t *word=&w->done;
                __atomic_store_n(word,1,__ATOMIC_RELEASE);
                if (n<sizeof(woken)/sizeof(*woken)) woken[n++]=word;
                else word_wake_one(word);
            }
        }
    }
    pthread_mutex_unlock(&s->mu);
    for (unsigned i=0;i<n;++i) word_wake_one(woken[i]);
    meter(M_SIGNALS,1); meter(M_SIGNAL_CYCLES,__rdtsc()-t0);
    return result;
}
static ABI int32_t sem_signal(uint32_t id,int32_t count) {
    if (runtime_timeline.signal) runtime_timeline.signal(7,(const void *)(uintptr_t)id); /* VKB: the frame timeline's guest signals */
    if (fast_mode()) return signal_fast(id,count);
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; ++signaled;
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next; w->done=1;
            host_check(pthread_cond_signal(w->wake));
        }
    }
    pthread_mutex_unlock(&lock);
    return result;
}
/* Cancel and delete: rare, so direct waiters are woken under the lock too (they do not take it when they wake). */
static int32_t wake_all(Sema *s,int32_t result) {
    int32_t count=0;
    while (s->first) {
        Waiter *w=s->first; s->first=w->next;
        w->result=result; ++count;
        if (w->wake) {
            w->done=1;
            host_check(pthread_cond_signal(w->wake));
        } else {
            uint32_t *word=&w->done;
            __atomic_store_n(word,1,__ATOMIC_RELEASE);
            word_wake_one(word);
        }
    }
    return count;
}
static ABI int32_t sem_cancel(uint32_t id,int32_t count,int32_t *waiters) {
    if (fast_mode()) {
        Sema *s=lookup_fast(id);
        if (!s) return ERR(3);
        pthread_mutex_lock(&s->mu);
        int32_t result=0;
        if (s->deleted) result=ERR(3);
        else if (count>s->maximum) result=ERR(22);
        else {
            int32_t n=wake_all(s,ERR(85));
            if (waiters) *waiters=n;
            s->count=count<0 ? s->initial : count;
        }
        pthread_mutex_unlock(&s->mu);
        return result;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count>s->maximum) result=ERR(22);
    else {
        int32_t n=wake_all(s,ERR(85));
        if (waiters) *waiters=n;
        s->count=count<0 ? s->initial : count;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t sem_delete(uint32_t id) {
    pthread_mutex_lock(&lock);
    Sema **p=&registry;
    while (*p && (*p)->id!=id) p=&(*p)->next;
    if (!*p) { pthread_mutex_unlock(&lock); return ERR(3); }
    if (fast_mode()) {
        /* out of the list and the table first; a thread that found it before sees `deleted` under its lock; the memory is kept */
        Sema *s=*p; *p=s->next;
        publish_fast(id,NULL);
        __atomic_add_fetch(&deleted,1,__ATOMIC_RELAXED);
        pthread_mutex_unlock(&lock);
        pthread_mutex_lock(&s->mu);
        s->deleted=1;
        wake_all(s,ERR(13));
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    Sema *s=*p; *p=s->next; s->deleted=1; ++deleted;
    if (runtime_verbose()) printf("Verbose: semaphore id=%u (%s) deleted, %zu deleted so far\n",id,s->name,deleted);
    wake_all(s,ERR(13));
    if (!s->active) free(s);
    pthread_mutex_unlock(&lock);
    return 0;
}
/* The game's signal for host code (the GPU library, tlggpu_set_game_sema_signal): the same as the game's call. */
int32_t runtime_sema_signal(uint32_t id, int32_t count) { return sem_signal(id,count); }
/* K4: the meters and the settings (RUNTIME_WAIT_*) for the GPU library's test endpoint (tlggpu_set_sema_test) */
void runtime_sema_test_hooks(void (**meters_fn)(uint64_t *,int),volatile uint64_t **spin) { *meters_fn=sema_meters; *spin=runtime_wait_settings; }
/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    if (fast_mode()) {
        Sema *s=lookup_fast(id); unsigned n=0;
        if (!s) return 0;
        pthread_mutex_lock(&s->mu);
        if (!s->deleted) for (Waiter *w=s->first;w;w=w->next) ++n;
        pthread_mutex_unlock(&s->mu);
        return n;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id); unsigned n=0;
    if (s) for (Waiter *w=s->first;w;w=w->next) ++n;
    pthread_mutex_unlock(&lock);
    return n;
}
uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name,"188x57JYp0g#libkernel")) return (uintptr_t)sem_create;
    if (!strcmp(name,"Zxa0VhQVTsk#libkernel")) return (uintptr_t)sem_wait;
    if (!strcmp(name,"4czppHBiriw#libkernel")) return (uintptr_t)sem_signal;
    if (!strcmp(name,"12wOHk8ywb0#libkernel")) return (uintptr_t)sem_poll;
    if (!strcmp(name,"4DM06U2BNEY#libkernel")) return (uintptr_t)sem_cancel;
    if (!strcmp(name,"R1Jvn8bSCW8#libkernel")) return (uintptr_t)sem_delete;
    return 0;
}
void runtime_sema_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu\n",
           created,deleted,acquired,signaled,timed_out);
    pthread_mutex_unlock(&lock);
}

