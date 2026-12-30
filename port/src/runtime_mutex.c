/* Linux pthread-backed opaque PS4 mutex handles. No guest threads yet.
 * Direct mode (TLG_DIRECT_WAIT=1, see runtime_word.h; default 0): a guest mutex is one word (`word`, and `native` is never locked), a condition variable is a queue of waiters in the order
 * they came, each asleep on its own word; a signal wakes exactly the first one, a broadcast all. Types, error codes, recursion and timeouts as before. */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_word.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <stdatomic.h>
#include <time.h>
#include <immintrin.h>
typedef struct { int type; } GuestAttr;
/* owner/depth: who holds it, for the freeze report (written only while holding the mutex). */
typedef struct {
    pthread_mutex_t native; void *owner; unsigned depth; char name[32];
    /* direct mode */
    uint32_t word; int type; const void *mine; /* `mine`: the holder's thread mark (`owner` is 1 for every host thread) */
} GuestMutex;
static _Thread_local char self_mark;
static size_t created;
static _Atomic size_t locks, unlocks;
/* Counted by every thread at every lock and unlock: each keeps 1024 to itself before it touches the shared count (the report may lack that many a thread). */
static inline void locked_once(void) { static _Thread_local unsigned mine; if ((++mine&1023)==0) atomic_fetch_add_explicit(&locks,1024,memory_order_relaxed); }
static inline void unlocked_once(void) { static _Thread_local unsigned mine; if ((++mine&1023)==0) atomic_fetch_add_explicit(&unlocks,1024,memory_order_relaxed); }
static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = malloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
/* Priority protocols need a PS4 scheduler; the value is validated and recorded only. */
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    free(*attr); *attr = NULL; return 0;
}
static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = calloc(1, sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    if (name) snprintf(mutex->name, sizeof(mutex->name), "%s", name);
    mutex->type = type;
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (!e) e = pthread_mutex_init(&mutex->native, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    *out = mutex; ++created; return 0;
}
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
/* Statically initialized handles (0/1) are created once, even under contention. */
static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
/* Holder of a mutex for the freeze report: the guest thread record, 1 for host threads. */
static void *holder(void) { void *self = runtime_thread_self(); return self ? self : (void *)1; }
static void took(GuestMutex *m) {
    void *self = holder();
    if (m->depth && m->owner == self) ++m->depth;
    else { m->owner = self; m->depth = 1; }
}
static void releasing(GuestMutex *m) {
    if (m->depth && m->owner == holder() && !--m->depth) m->owner = NULL;
}
/* Direct mode. Type 1 and 4: error check, 2: recursive, 3: normal (a second lock by the holder waits for ever, anybody may unlock). */
static int held_by_me(GuestMutex *m) { return __atomic_load_n(&m->mine, __ATOMIC_RELAXED) == &self_mark; } /* only this thread writes its own mark: no race for the answer */
static int direct_lock(GuestMutex *m, int64_t deadline) {
    if (held_by_me(m)) {
        if (m->type == 2) return 0; /* took() counts it */
        if (m->type != 3) return EDEADLK;
    }
    const int e = word_lock_until(&m->word, deadline);
    if (!e) __atomic_store_n(&m->mine, &self_mark, __ATOMIC_RELAXED);
    return e;
}
static int direct_trylock(GuestMutex *m) {
    if (held_by_me(m)) return m->type == 2 ? 0 : EBUSY;
    if (!word_trylock(&m->word)) return EBUSY;
    __atomic_store_n(&m->mine, &self_mark, __ATOMIC_RELAXED);
    return 0;
}
/* Gives the whole mutex back, whatever the depth */
static void direct_release(GuestMutex *m) {
    m->owner = NULL; m->depth = 0;
    __atomic_store_n(&m->mine, NULL, __ATOMIC_RELAXED);
    word_unlock(&m->word);
}
/* A contended lock marks the wait (the uncontended path only adds the trylock). An error-check
 * mutex the caller holds fails the trylock with EBUSY and the lock with EDEADLK, as before. */
static int32_t lock_mutex(GuestMutex **mutex, uintptr_t frame) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    GuestMutex *m = *mutex;
    const int direct = direct_wait();
    int r = direct ? direct_trylock(m) : pthread_mutex_trylock(&m->native);
    /* Taken: most are held for a microsecond or less (Havok's task queue: every physics thread takes it after every task), a sleep and a wake-up cost tens. So look a few times first. */
    if (r == EBUSY && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) != holder()) {
        for (uint64_t looks = __atomic_load_n(&runtime_wait_settings[RUNTIME_WAIT_SPIN_MUTEX], __ATOMIC_RELAXED); looks; --looks) {
            _mm_pause();
            if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED)) continue;
            r = direct ? direct_trylock(m) : pthread_mutex_trylock(&m->native);
            if (r != EBUSY) break;
        }
    }
    if (r == EBUSY) {
        runtime_wait_begin("mutex", m, m->name, (const void *const *)&m->owner, frame);
        r = direct ? direct_lock(m, 0) : pthread_mutex_lock(&m->native);
        runtime_wait_end();
    }
    e = orbis_error(r);
    if (!e) { locked_once(); took(m); }
    return e;
}
static ABI int32_t mutex_lock(GuestMutex **mutex) { return lock_mutex(mutex, RUNTIME_GUEST_FRAME()); }
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    e = orbis_error(direct_wait() ? direct_trylock(*mutex) : pthread_mutex_trylock(&(*mutex)->native));
    if (!e) { locked_once(); took(*mutex); }
    return e;
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
    GuestMutex *m = *mutex;
    if (direct_wait()) {
        if (!held_by_me(m) && m->type != 3) return orbis_error(EPERM);
        if (m->type == 2 && m->depth > 1) --m->depth;
        else direct_release(m);
        unlocked_once();
        return 0;
    }
    void *owner = m->owner;
    unsigned depth = m->depth;
    releasing(m);
    int32_t e = orbis_error(pthread_mutex_unlock(&m->native));
    if (!e) unlocked_once();
    else { m->owner = owner; m->depth = depth; } /* not unlocked: still held as before */
    return e;
}
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
    if (direct_wait() && __atomic_load_n(&(*mutex)->word, __ATOMIC_ACQUIRE)) return orbis_error(EBUSY);
    int e = pthread_mutex_destroy(&(*mutex)->native);
    if (!e) { free(*mutex); *mutex = (GuestMutex *)(uintptr_t)2; }
    return orbis_error(e);
}
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    uintptr_t frame = RUNTIME_GUEST_FRAME();
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    GuestMutex *m = *mutex;
    runtime_wait_begin("mutex (timed)", m, m->name, (const void *const *)&m->owner, frame);
    e = timed_error(direct_wait() ? direct_lock(m, (int64_t)end.tv_sec * 1000000000 + end.tv_nsec) : pthread_mutex_timedlock(&m->native, &end));
    runtime_wait_end();
    if (!e) { locked_once(); took(m); }
    return e;
}
/* Condition variables: opaque handles over host pthread_cond (CLOCK_REALTIME,
 * like FreeBSD's default), sharing the host mutex behind GuestMutex. */
typedef struct CondWaiter { uint32_t done; struct CondWaiter *next; } CondWaiter; /* direct mode; on the waiter's stack */
typedef struct {
    pthread_cond_t native; char name[32];
    uint32_t lock; CondWaiter *first, *last; /* direct mode: the queue, under `lock` */
} GuestCond;
static size_t conds, waits, wakeups;
static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = calloc(1, sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    if (name) snprintf(c->name, sizeof(c->name), "%s", name);
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { free(c); return orbis_error(e); }
    *out = c; ++conds; return 0;
}
static int32_t ensure_cond(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if (__atomic_load_n((uintptr_t *)cond, __ATOMIC_ACQUIRE) >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*cond < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if ((uintptr_t)*cond < 2) return 0;
    if (direct_wait()) {
        word_lock(&(*cond)->lock);
        const int busy = (*cond)->first != NULL;
        word_unlock(&(*cond)->lock);
        if (busy) return orbis_error(EBUSY);
    }
    int e = pthread_cond_destroy(&(*cond)->native);
    if (!e) { free(*cond); *cond = NULL; }
    return orbis_error(e);
}
/* Direct mode. The waiter is in the queue before the mutex is given back, so a signal of whoever takes the mutex next finds it. */
static int direct_cond_wait(GuestCond *c, GuestMutex *m, const struct timespec *end) {
    CondWaiter w = {0, NULL};
    if (end && end->tv_sec > 9000000000) end = NULL; /* past what 64 bits of ns hold: no limit */
    const int64_t deadline = end ? (int64_t)end->tv_sec * 1000000000 + end->tv_nsec : 0;
    int r = 0;
    word_lock(&c->lock);
    if (c->last) c->last->next = &w;
    else c->first = &w;
    c->last = &w;
    word_unlock(&c->lock);
    direct_release(m);
    while (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
        int64_t left = -1;
        if (end) {
            left = deadline - word_now_ns();
            if (left <= 0) { /* out of the queue, unless a signal was faster (both look under the lock) */
                word_lock(&c->lock);
                if (!w.done) {
                    CondWaiter *before = NULL, *q = c->first;
                    while (q != &w) before = q, q = q->next;
                    if (before) before->next = w.next;
                    else c->first = w.next;
                    if (c->last == &w) c->last = before;
                    r = ETIMEDOUT;
                }
                word_unlock(&c->lock);
                break;
            }
        }
        word_wait(&w.done, 0, left);
    }
    word_lock(&m->word);
    __atomic_store_n(&m->mine, &self_mark, __ATOMIC_RELAXED);
    return r;
}
/* Signal: the first waiter; broadcast: all. The woken do not take `lock`; the wake of a single one comes after the unlock. */
static void direct_cond_wake(GuestCond *c, int all) {
    word_lock(&c->lock);
    CondWaiter *w = c->first;
    uint32_t *single = NULL;
    if (w && !all) {
        c->first = w->next;
        if (!c->first) c->last = NULL;
        single = &w->done;
        __atomic_store_n(single, 1, __ATOMIC_RELEASE); /* the record may be gone from here on */
    } else if (w) {
        c->first = c->last = NULL;
        while (w) {
            CondWaiter *next = w->next;
            uint32_t *word = &w->done;
            __atomic_store_n(word, 1, __ATOMIC_RELEASE);
            word_wake_one(word);
            w = next;
        }
    }
    word_unlock(&c->lock);
    if (single) word_wake_one(single);
}
/* The mutex is released while waiting: its holder is cleared for the report, then restored.
 * A caller that does not hold the mutex gets EPERM at once, as from the PS4's libthr: the host
 * wait would return holding a mutex the guest never unlocks. inFAMOUS's Wwise job wait (guest
 * 0x803e90) waits on a mutex it has just unlocked, and the leaked lock froze it (#586, #628). */
static int wait_cond(GuestCond *c, GuestMutex *m, const struct timespec *end, uintptr_t frame) {
    if (!m->depth || m->owner != holder()) return EPERM;
    void *owner = m->owner;
    unsigned depth = m->depth;
    m->owner = NULL; m->depth = 0;
    runtime_wait_begin(end ? "condition variable (timed)" : "condition variable", c, c->name, NULL, frame);
    int r = direct_wait() ? direct_cond_wait(c, m, end) : end ? pthread_cond_timedwait(&c->native, &m->native, end) : pthread_cond_wait(&c->native, &m->native);
    runtime_wait_end();
    m->owner = owner; m->depth = depth;
    return r;
}
static int32_t cond_wait_at(GuestCond **cond, GuestMutex **mutex, uintptr_t frame) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    ++waits;
    return orbis_error(wait_cond(*cond, *mutex, NULL, frame));
}
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) { return cond_wait_at(cond, mutex, RUNTIME_GUEST_FRAME()); }
static int32_t cond_wait_until(GuestCond **cond, GuestMutex **mutex, const struct timespec *end, uintptr_t frame) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3 || !end) return orbis_error(EINVAL);
    ++waits;
    return timed_error(wait_cond(*cond, *mutex, end, frame));
}
static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
    uintptr_t frame = RUNTIME_GUEST_FRAME();
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end, frame);
}
static ABI int32_t cond_signal(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (runtime_timeline.signal) runtime_timeline.signal(5,*cond); /* VKB: the frame timeline's guest signals */
    ++wakeups;
    if (direct_wait()) { direct_cond_wake(*cond, 0); return 0; }
    return orbis_error(pthread_cond_signal(&(*cond)->native));
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (runtime_timeline.signal) runtime_timeline.signal(6,*cond);
    ++wakeups;
    if (direct_wait()) { direct_cond_wake(*cond, 1); return 0; }
    return orbis_error(pthread_cond_broadcast(&(*cond)->native));
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs, uintptr_t frame) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end, frame);
}
/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(GuestMutex **out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(GuestMutex **m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(GuestMutex **m) { return posix_result(lock_mutex(m, RUNTIME_GUEST_FRAME())); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait_at(c, m, RUNTIME_GUEST_FRAME())); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t, RUNTIME_GUEST_FRAME())); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
static ABI int32_t condattr_init(void **attr) {
    if (!attr) return (int32_t)0x80020016; /* EINVAL */
    *attr=calloc(1,16);
    return *attr ? 0 : (int32_t)0x8002000C; /* ENOMEM */
}
static ABI int32_t condattr_destroy(void **attr) {
    if (!attr || !*attr) return (int32_t)0x80020016;
    free(*attr); *attr=NULL; return 0;
}
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"m5-2bsNfv7s#libkernel")) return (uintptr_t)condattr_init;
    if (!strcmp(name,"waPcxYiR3WA#libkernel")) return (uintptr_t)condattr_destroy;
    if (!strcmp(name,"0TyVk4MSLt0#libkernel")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#libkernel")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#libkernel")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#libkernel")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#libkernel")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#libkernel")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#libkernel")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#libkernel")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#libkernel")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#libkernel")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#libkernel")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#libkernel")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#libkernel")) return (uintptr_t)mutex_timedlock;
    if (!strcmp(name,"dQHWEsJtoE4#libkernel")) return (uintptr_t)posix_attr_init;
    if (!strcmp(name,"mDmgMOGVUqg#libkernel")) return (uintptr_t)posix_attr_type;
    if (!strcmp(name,"HF7lK46xzjY#libkernel")) return (uintptr_t)posix_attr_destroy;
    if (!strcmp(name,"ttHNfU+qDBU#libkernel")) return (uintptr_t)posix_mutex_init;
    if (!strcmp(name,"ltCfaGr2JGE#libkernel")) return (uintptr_t)posix_mutex_destroy;
    if (!strcmp(name,"7H0iTOciTLo#libkernel")) return (uintptr_t)posix_mutex_lock;
    if (!strcmp(name,"K-jXhbt2gn4#libkernel")) return (uintptr_t)posix_mutex_trylock;
    if (!strcmp(name,"2Z+PpY6CaJg#libkernel")) return (uintptr_t)posix_mutex_unlock;
    if (!strcmp(name, "F8bUHwAG284#libkernel")) return (uintptr_t)attr_init;
    if (!strcmp(name, "iMp8QpE+XO4#libkernel")) return (uintptr_t)attr_type;
    if (!strcmp(name, "smWEktiyyG0#libkernel")) return (uintptr_t)attr_destroy;
    if (!strcmp(name, "1FGvU0i9saQ#libkernel")) return (uintptr_t)attr_protocol;
    if (!strcmp(name, "cmo1RIYva9o#libkernel")) return (uintptr_t)mutex_init;
    if (!strcmp(name, "9UK1vLZQft4#libkernel")) return (uintptr_t)mutex_lock;
    if (!strcmp(name, "upoVrzMHFeE#libkernel")) return (uintptr_t)mutex_trylock;
    if (!strcmp(name, "tn3VlD0hG60#libkernel")) return (uintptr_t)mutex_unlock;
    if (!strcmp(name, "2Of0f+3mhhE#libkernel")) return (uintptr_t)mutex_destroy;
    return 0;
}
void runtime_mutex_report(void) {
    printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu\n", created, (size_t)locks, (size_t)unlocks);
    printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu\n", conds, waits, wakeups);
}

