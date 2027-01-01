/* Sleeping on a 32-bit word and waking the sleeper, straight from the OS (WaitOnAddress / futex). Used by the game's semaphores and event flags when TLG_DIRECT_WAIT=1 (default 0: the host's
 * pthread objects; read once). Semaphores also take this way by themselves on a machine with threads to spare (runtime.h, RUNTIME_WAIT_DIRECT_SEMA).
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
#include <time.h>
#include "platform/switches.h"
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
        m=switch_one(TLG_DIRECT_WAIT);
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
#endif
