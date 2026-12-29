/* Sleeping on a 32-bit word and waking the sleeper, straight from the OS (WaitOnAddress / futex), and a mutex made of one word. Used by the game's semaphores, event flags, mutexes and
 * condition variables when TLG_DIRECT_WAIT=1 (default 0: the way of before, the host's pthread objects; read once).
 *
 * Why a wake may come after the unlock. A wake names an address, nothing is read or written there: if the waiter has gone on already (its record was on its stack), or the object was freed,
 * the wake reaches nobody, or it reaches a later sleeper on the same address, which looks at its word once more and sleeps again (every sleeper here loops on its word). What must not happen
 * is a read or a write of the waiter's memory after the store that lets it go; every such access is in front of that store.
 *
 * word_wait may return for no reason. The word must be looked at again. */
#ifndef RUNTIME_WORD_H
#define RUNTIME_WORD_H
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h> /* WaitOnAddress, WakeByAddress*; the library "synchronization" */
#else
#include <limits.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

static inline int direct_wait(void) {
    static int mode=-1;
    int m=__atomic_load_n(&mode,__ATOMIC_RELAXED);
    if (m<0) {
        const char *e=getenv("TLG_DIRECT_WAIT");
        m=e && *e=='1';
        __atomic_store_n(&mode,m,__ATOMIC_RELAXED);
    }
    return m;
}
/* Sleeps while *word is `expected`, at most `ns` nanoseconds (below 0: no limit) */
static inline void word_wait(uint32_t *word,uint32_t expected,int64_t ns) {
#ifdef _WIN32
    unsigned long ms=0xffffffffu;
    if (ns>=0) {
        const uint64_t up=((uint64_t)ns+999999)/1000000;
        ms=up<0xfffffffeu ? (unsigned long)up : 0xfffffffeu;
    }
    WaitOnAddress(word,&expected,sizeof(expected),ms);
#else
    struct timespec limit={.tv_sec=(time_t)(ns/1000000000),.tv_nsec=(long)(ns%1000000000)};
    syscall(SYS_futex,word,FUTEX_WAIT_PRIVATE,expected,ns<0 ? NULL : &limit,NULL,0);
#endif
}
static inline void word_wake_one(uint32_t *word) {
#ifdef _WIN32
    WakeByAddressSingle(word);
#else
    syscall(SYS_futex,word,FUTEX_WAKE_PRIVATE,1,NULL,NULL,0);
#endif
}
static inline void word_wake_all(uint32_t *word) {
#ifdef _WIN32
    WakeByAddressAll(word);
#else
    syscall(SYS_futex,word,FUTEX_WAKE_PRIVATE,INT_MAX,NULL,NULL,0);
#endif
}
/* CLOCK_REALTIME in ns: the clock of the guest's absolute deadlines */
static inline int64_t word_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME,&t);
    return (int64_t)t.tv_sec*1000000000+t.tv_nsec;
}

/* A mutex in one word: 0 free, 1 held, 2 held and somebody may sleep for it. */
static inline int word_trylock(uint32_t *word) {
    uint32_t free_=0;
    return __atomic_compare_exchange_n(word,&free_,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);
}
/* Waits for it, until `deadline` (word_now_ns) if not 0. 0, or ETIMEDOUT. The exchange comes before the look at the clock: a sleeper that was woken takes a free mutex even when its
 * time is just over, so that the one wake of an unlock is never lost. */
static inline int word_lock_until(uint32_t *word,int64_t deadline) {
    if (word_trylock(word)) return 0;
    for (;;) {
        if (__atomic_exchange_n(word,2,__ATOMIC_ACQUIRE)==0) return 0;
        int64_t left=-1;
        if (deadline) {
            left=deadline-word_now_ns();
            if (left<=0) return ETIMEDOUT;
        }
        word_wait(word,2,left);
    }
}
static inline void word_lock(uint32_t *word) { word_lock_until(word,0); }
static inline void word_unlock(uint32_t *word) {
    if (__atomic_exchange_n(word,0,__ATOMIC_RELEASE)==2) word_wake_one(word);
}
#endif
