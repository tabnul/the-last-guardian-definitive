#define _GNU_SOURCE
#include "runtime.h"
#include <stdlib.h>

/* The settings menu of the GPU library restarts through probe.c, which tests do not link. */
void runtime_restart(void) { abort(); }
/* The menu's door label (tlg_overlay.cpp, tlg_lua.cpp) also lives in probe.c. */
void tlg_door_closed(void) {}
void tlg_door_menu_gone(void) {}
int tlg_door_label(float *x, float *y, int *title) { (void)x; (void)y; (void)title; return 0; }
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <stdlib.h>
typedef int32_t (ABI *Create)(uint32_t *,const char *,uint32_t,int32_t,int32_t,const void *);
typedef int32_t (ABI *CountOp)(uint32_t,int32_t);
typedef int32_t (ABI *Wait)(uint32_t,int32_t,uint32_t *);
typedef int32_t (ABI *Delete)(uint32_t);
typedef int32_t (ABI *Cancel)(uint32_t,int32_t,int32_t *);
#define GET(t,n) ((t)runtime_resolve(n,0))
static Create create;
static CountOp poll_sem,signal_sem;
static Wait wait_sem;
static Delete delete_sem;
static Cancel cancel_sem;
static void setup(void) {
    runtime_start(1);
    create=GET(Create,"188x57JYp0g#libkernel");
    poll_sem=GET(CountOp,"12wOHk8ywb0#libkernel");
    signal_sem=GET(CountOp,"4czppHBiriw#libkernel");
    wait_sem=GET(Wait,"Zxa0VhQVTsk#libkernel");
    delete_sem=GET(Delete,"R1Jvn8bSCW8#libkernel");
    cancel_sem=GET(Cancel,"4DM06U2BNEY#libkernel");
    assert(create && poll_sem && signal_sem && wait_sem && delete_sem && cancel_sem);
}
static void lifecycle(void) {
    struct { uint32_t handle,canary; } s={0,0xdeadbeef};
    assert((uint32_t)create(NULL,"test",1,0,1,NULL)==0x80020016);
    assert((uint32_t)create(&s.handle,"test",1,2,1,NULL)==0x80020016);
    assert(create(&s.handle,"test",2,2,3,NULL)==0 && s.canary==0xdeadbeef);
    uint32_t old=s.handle,timeout=1000000;
    assert(wait_sem(s.handle,2,&timeout)==0 && timeout==1000000);
    assert((uint32_t)poll_sem(s.handle,1)==0x80020010);
    timeout=0;
    assert((uint32_t)wait_sem(s.handle,1,&timeout)==0x8002003c);
    assert((uint32_t)signal_sem(s.handle,4)==0x80020016);
    assert((uint32_t)poll_sem(s.handle,0)==0x80020016);
    assert((uint32_t)signal_sem(s.handle,-1)==0x80020016);
    assert(signal_sem(s.handle,3)==0);
    assert((uint32_t)signal_sem(s.handle,INT_MAX)==0x80020016);
    assert(poll_sem(s.handle,3)==0);
    int32_t n=-1;
    assert(cancel_sem(s.handle,-1,&n)==0 && n==0);
    assert(poll_sem(s.handle,2)==0);
    assert(delete_sem(s.handle)==0);
    assert((uint32_t)delete_sem(s.handle)==0x80020003);
    assert((uint32_t)signal_sem(s.handle,1)==0x80020003);
    assert(create(&s.handle,"test",1,0,1,NULL)==0 && s.handle!=old);
    assert((uint32_t)poll_sem(old,1)==0x80020003);
    timeout=1000;
    assert((uint32_t)wait_sem(s.handle,1,&timeout)==0x8002003c && timeout==0);
    assert(runtime_sema_waiters(s.handle)==0);
    assert(signal_sem(s.handle,1)==0 && poll_sem(s.handle,1)==0);
    assert(delete_sem(s.handle)==0);
}
typedef struct { uint32_t id; int32_t need,result; uint32_t timeout; } Task;
static void *waiter(void *p) { Task *t=p; t->result=wait_sem(t->id,t->need,&t->timeout); return NULL; }
static void enrolled(uint32_t id,unsigned count) {
    const struct timespec nap={0,1000000};
    for (int i=0;i<2000;++i) {
        if (runtime_sema_waiters(id)==count) return;
        nanosleep(&nap,NULL);
    }
    assert(!"waiter enrollment timed out");
}
static void concurrency(void) {
    uint32_t id;
    assert(create(&id,"fifo",1,0,3,NULL)==0);
    Task a={id,1,99,5000000},b={id,1,99,5000000};
    pthread_t first,second;
    assert(pthread_create(&first,NULL,waiter,&a)==0); enrolled(id,1);
    assert(pthread_create(&second,NULL,waiter,&b)==0); enrolled(id,2);
    assert(signal_sem(id,1)==0);
    assert(pthread_join(first,NULL)==0 && a.result==0 && a.timeout<=5000000);
    assert(runtime_sema_waiters(id)==1 && (uint32_t)poll_sem(id,1)==0x80020010);
    assert(signal_sem(id,1)==0);
    assert(pthread_join(second,NULL)==0 && b.result==0);
    /* A request that fits can pass an earlier larger request, matching the
       researched kernel semaphore model. No tokens are partially consumed. */
    a=(Task){id,2,99,5000000}; b=(Task){id,1,99,5000000};
    assert(pthread_create(&first,NULL,waiter,&a)==0); enrolled(id,1);
    assert(pthread_create(&second,NULL,waiter,&b)==0); enrolled(id,2);
    assert(signal_sem(id,1)==0);
    assert(pthread_join(second,NULL)==0 && b.result==0);
    assert(runtime_sema_waiters(id)==1);
    assert(signal_sem(id,2)==0);
    assert(pthread_join(first,NULL)==0 && a.result==0);
    assert(delete_sem(id)==0);
}
static void cancellation(void) {
    uint32_t id;
    assert(create(&id,"cancel",1,0,2,NULL)==0);
    Task a={id,1,99,5000000},b={id,1,99,5000000};
    pthread_t first,second;
    assert(pthread_create(&first,NULL,waiter,&a)==0); enrolled(id,1);
    assert(pthread_create(&second,NULL,waiter,&b)==0); enrolled(id,2);
    int32_t n=-1;
    assert(cancel_sem(id,1,&n)==0 && n==2);
    assert(pthread_join(first,NULL)==0 && (uint32_t)a.result==0x80020055);
    assert(pthread_join(second,NULL)==0 && (uint32_t)b.result==0x80020055);
    assert(a.timeout==0 && b.timeout==0 && poll_sem(id,1)==0);
    a=(Task){id,1,99,5000000}; b=(Task){id,1,99,5000000};
    assert(pthread_create(&first,NULL,waiter,&a)==0); enrolled(id,1);
    assert(pthread_create(&second,NULL,waiter,&b)==0); enrolled(id,2);
    assert(delete_sem(id)==0);
    assert(pthread_join(first,NULL)==0 && (uint32_t)a.result==0x8002000d);
    assert(pthread_join(second,NULL)==0 && (uint32_t)b.result==0x8002000d);
    assert((uint32_t)poll_sem(id,1)==0x80020003);
}
/* ---- Under load (both ways of waiting: the program is run once with TLG_DIRECT_WAIT=0 and once with 1) ---- */
static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static uint32_t rnd(uint32_t *s) { *s^=*s<<13; *s^=*s>>17; *s^=*s<<5; return *s; }
#define THREADS 8
static uint32_t load_id;
static int stop_load;
static uint64_t taken_total,given_total;
static void *taker(void *p) {
    uint32_t seed=(uint32_t)(uintptr_t)p+1;
    while (!__atomic_load_n(&stop_load,__ATOMIC_ACQUIRE)) {
        const int32_t need=1+(int32_t)(rnd(&seed)%3);
        uint32_t timeout=1+rnd(&seed)%2000;
        const int32_t r=wait_sem(load_id,need,&timeout);
        if (!r) __atomic_add_fetch(&taken_total,(uint64_t)need,__ATOMIC_RELAXED);
        else assert((uint32_t)r==0x8002003c && timeout==0);
    }
    return NULL;
}
static void *giver(void *p) {
    uint32_t seed=(uint32_t)(uintptr_t)p+100;
    for (int i=0;i<20000;++i) {
        const int32_t n=1+(int32_t)(rnd(&seed)%4);
        if (!signal_sem(load_id,n)) __atomic_add_fetch(&given_total,(uint64_t)n,__ATOMIC_RELAXED);
        if (rnd(&seed)%512==0) { const struct timespec nap={0,(long)(rnd(&seed)%200000)}; nanosleep(&nap,NULL); }
    }
    return NULL;
}
/* Timeouts next to signals: nothing that was given is lost or taken twice. */
static void load_counts(void) {
    assert(create(&load_id,"load",1,0,1000000,NULL)==0);
    stop_load=0; taken_total=given_total=0;
    pthread_t takers[THREADS],givers[4];
    for (int i=0;i<THREADS;++i) assert(pthread_create(&takers[i],NULL,taker,(void *)(uintptr_t)i)==0);
    for (int i=0;i<4;++i) assert(pthread_create(&givers[i],NULL,giver,(void *)(uintptr_t)i)==0);
    for (int i=0;i<4;++i) assert(pthread_join(givers[i],NULL)==0);
    __atomic_store_n(&stop_load,1,__ATOMIC_RELEASE);
    for (int i=0;i<THREADS;++i) assert(pthread_join(takers[i],NULL)==0);
    assert(runtime_sema_waiters(load_id)==0);
    uint64_t left=0;
    while (!poll_sem(load_id,1)) ++left;
    assert(given_total==taken_total+left);
    assert(delete_sem(load_id)==0);
}
static void *until_deleted(void *p) {
    uint32_t seed=(uint32_t)(uintptr_t)p+7;
    for (;;) {
        uint32_t timeout=1+rnd(&seed)%3000;
        const int32_t r=wait_sem(load_id,1,rnd(&seed)%2 ? &timeout : NULL);
        if ((uint32_t)r==0x8002000d || (uint32_t)r==0x80020003) return NULL;
        assert(!r || (uint32_t)r==0x8002003c || (uint32_t)r==0x80020055);
    }
}
/* Cancel and delete while others wait and signal: every waiter comes back. */
static void load_cancel_delete(void) {
    uint32_t seed=5;
    for (int round=0;round<200;++round) {
        assert(create(&load_id,"load-cancel",1,0,4,NULL)==0);
        pthread_t waiters[THREADS];
        for (int i=0;i<THREADS;++i) assert(pthread_create(&waiters[i],NULL,until_deleted,(void *)(uintptr_t)(round*THREADS+i))==0);
        for (int i=0;i<200;++i) {
            signal_sem(load_id,1+(int32_t)(rnd(&seed)%3));
            if (rnd(&seed)%8==0) { int32_t n=-1; assert(cancel_sem(load_id,-1,&n)==0 && n>=0 && n<=THREADS); }
        }
        assert(delete_sem(load_id)==0);
        for (int i=0;i<THREADS;++i) assert(pthread_join(waiters[i],NULL)==0);
    }
}
#define ROUNDS 20000
static uint32_t ping_id,pong_id;
static void *pong(void *p) {
    (void)p;
    for (int i=0;i<ROUNDS;++i) { assert(wait_sem(ping_id,1,NULL)==0); assert(signal_sem(pong_id,1)==0); }
    return NULL;
}
static void handover_sema(void) {
    assert(create(&ping_id,"ping",1,0,1,NULL)==0 && create(&pong_id,"pong",1,0,1,NULL)==0);
    pthread_t t;
    assert(pthread_create(&t,NULL,pong,NULL)==0);
    const uint64_t from=mono_ns();
    for (int i=0;i<ROUNDS;++i) { assert(signal_sem(ping_id,1)==0); assert(wait_sem(pong_id,1,NULL)==0); }
    printf("semaphore hand-over: %llu ns\n",(unsigned long long)((mono_ns()-from)/(2*ROUNDS)));
    assert(pthread_join(t,NULL)==0);
    assert(delete_sem(ping_id)==0 && delete_sem(pong_id)==0);
}

/* ---- Mutexes and condition variables ---- */
typedef int32_t (ABI *MutexInit)(void **,void **,const char *);
typedef int32_t (ABI *MutexOp)(void **);
typedef int32_t (ABI *TimedLock)(void **,uint32_t);
typedef int32_t (ABI *AttrType)(void **,int);
typedef int32_t (ABI *CondInit)(void **,void **,const char *);
typedef int32_t (ABI *CondWait)(void **,void **);
typedef int32_t (ABI *CondTimed)(void **,void **,uint32_t);
static MutexInit m_init;
static MutexOp m_lock,m_trylock,m_unlock,m_destroy,a_init,a_destroy,c_destroy,c_signal,c_broadcast;
static TimedLock m_timedlock;
static AttrType a_type;
static CondInit c_init;
static CondWait c_wait;
static CondTimed c_timedwait;
static void setup_locks(void) {
    a_init=GET(MutexOp,"F8bUHwAG284#libkernel"); a_type=GET(AttrType,"iMp8QpE+XO4#libkernel"); a_destroy=GET(MutexOp,"smWEktiyyG0#libkernel");
    m_init=GET(MutexInit,"cmo1RIYva9o#libkernel"); m_lock=GET(MutexOp,"9UK1vLZQft4#libkernel"); m_trylock=GET(MutexOp,"upoVrzMHFeE#libkernel");
    m_unlock=GET(MutexOp,"tn3VlD0hG60#libkernel"); m_destroy=GET(MutexOp,"2Of0f+3mhhE#libkernel"); m_timedlock=GET(TimedLock,"IafI2PxcPnQ#libkernel");
    c_init=GET(CondInit,"2Tb92quprl0#libkernel"); c_destroy=GET(MutexOp,"g+PZd2hiacg#libkernel"); c_wait=GET(CondWait,"WKAXJ4XBPQ4#libkernel");
    c_timedwait=GET(CondTimed,"BmMjYxmew1w#libkernel"); c_signal=GET(MutexOp,"kDh-NfxgMtE#libkernel"); c_broadcast=GET(MutexOp,"JGgj7Uvrl+A#libkernel");
    assert(a_init && a_type && a_destroy && m_init && m_lock && m_trylock && m_unlock && m_destroy && m_timedlock && c_init && c_destroy && c_wait && c_timedwait && c_signal && c_broadcast);
}
static void *shared_mutex,*shared_cond,*other_cond;
static uint64_t counter;
static void *incrementer(void *p) {
    const int recursive=(int)(uintptr_t)p;
    for (int i=0;i<20000;++i) {
        if (i%3==0) { if (m_trylock(&shared_mutex)) assert(m_lock(&shared_mutex)==0); }
        else assert(m_lock(&shared_mutex)==0);
        if (recursive) assert(m_lock(&shared_mutex)==0);
        ++counter;
        if (recursive) assert(m_unlock(&shared_mutex)==0);
        assert(m_unlock(&shared_mutex)==0);
    }
    return NULL;
}
static void *lock_from_outside(void *p) {
    (void)p;
    assert((uint32_t)m_trylock(&shared_mutex)==0x80020010);
    assert((uint32_t)m_unlock(&shared_mutex)==0x80020001); /* not the holder */
    assert((uint32_t)m_timedlock(&shared_mutex,2000)==0x8002003c);
    return NULL;
}
static void mutex_load(void) {
    for (int type=1;type<=2;++type) {
        void *attr=NULL;
        assert(a_init(&attr)==0 && a_type(&attr,type)==0 && m_init(&shared_mutex,&attr,"load")==0 && a_destroy(&attr)==0);
        assert(m_lock(&shared_mutex)==0);
        pthread_t t[THREADS];
        assert(pthread_create(&t[0],NULL,lock_from_outside,NULL)==0 && pthread_join(t[0],NULL)==0);
        assert((uint32_t)m_destroy(&shared_mutex)==0x80020010);
        assert(m_unlock(&shared_mutex)==0);
        counter=0;
        for (int i=0;i<THREADS;++i) assert(pthread_create(&t[i],NULL,incrementer,(void *)(uintptr_t)(type==2))==0);
        for (int i=0;i<THREADS;++i) assert(pthread_join(t[i],NULL)==0);
        assert(counter==(uint64_t)THREADS*20000);
        assert(m_destroy(&shared_mutex)==0);
    }
}
static uint64_t queued,consumed;
static int closed;
static void *consumer(void *p) {
    const int timed=(int)(uintptr_t)p&1;
    assert(m_lock(&shared_mutex)==0);
    for (;;) {
        while (!queued && !closed) {
            if (timed) { const int32_t r=c_timedwait(&shared_cond,&shared_mutex,500); assert(!r || (uint32_t)r==0x8002003c); }
            else assert(c_wait(&shared_cond,&shared_mutex)==0);
        }
        if (!queued) break;
        --queued; ++consumed;
        assert(c_signal(&other_cond)==0);
    }
    assert(m_unlock(&shared_mutex)==0);
    return NULL;
}
/* One signal for each thing put in: a lost wake-up hangs here (the consumers without a time limit). */
static void cond_load(void) {
    assert(m_init(&shared_mutex,NULL,"queue")==0 && c_init(&shared_cond,NULL,"queue")==0 && c_init(&other_cond,NULL,"room")==0);
    queued=consumed=0; closed=0;
    pthread_t t[THREADS];
    for (int i=0;i<THREADS;++i) assert(pthread_create(&t[i],NULL,consumer,(void *)(uintptr_t)i)==0);
    const uint64_t from=mono_ns();
    for (int i=0;i<ROUNDS;++i) {
        assert(m_lock(&shared_mutex)==0);
        ++queued;
        assert(c_signal(&shared_cond)==0);
        while (queued) assert(c_wait(&other_cond,&shared_mutex)==0);
        assert(m_unlock(&shared_mutex)==0);
    }
    printf("condition variable round: %llu ns\n",(unsigned long long)((mono_ns()-from)/ROUNDS));
    assert(m_lock(&shared_mutex)==0);
    closed=1;
    assert(c_broadcast(&shared_cond)==0);
    assert(m_unlock(&shared_mutex)==0);
    for (int i=0;i<THREADS;++i) assert(pthread_join(t[i],NULL)==0);
    assert(consumed==ROUNDS);
    assert(c_destroy(&shared_cond)==0 && c_destroy(&other_cond)==0 && m_destroy(&shared_mutex)==0);
}

/* ---- Event flags ---- */
typedef int32_t (ABI *EfCreate)(void **,const char *,uint32_t,uint64_t,const void *);
typedef int32_t (ABI *EfOne)(void *);
typedef int32_t (ABI *EfSet)(void *,uint64_t);
typedef int32_t (ABI *EfWait)(void *,uint64_t,uint32_t,uint64_t *,uint32_t *);
static EfCreate ef_new;
static EfOne ef_del;
static EfSet ef_put;
static EfWait ef_get;
static void *ef_ping,*ef_pong;
static void *ef_echo(void *p) {
    (void)p;
    for (int i=0;i<ROUNDS;++i) { assert(ef_get(ef_ping,1,0x11,NULL,NULL)==0); assert(ef_put(ef_pong,1)==0); }
    assert((uint32_t)ef_get(ef_ping,1,0x11,NULL,NULL)==0x80020003); /* deleted while it waits */
    return NULL;
}
static void event_flags(void) {
    ef_new=GET(EfCreate,"BpFoboUJoZU#libkernel"); ef_del=GET(EfOne,"8mql9OcQnd4#libkernel");
    ef_put=GET(EfSet,"IOnSvHzqu6A#libkernel"); ef_get=GET(EfWait,"JTvBflhYazQ#libkernel");
    assert(ef_new && ef_del && ef_put && ef_get);
    assert(ef_new(&ef_ping,"ping",0x20,0,NULL)==0 && ef_new(&ef_pong,"pong",0x20,0,NULL)==0);
    uint32_t timeout=1000;
    assert((uint32_t)ef_get(ef_pong,1,0x11,NULL,&timeout)==0x8002003c && timeout==0);
    pthread_t t;
    assert(pthread_create(&t,NULL,ef_echo,NULL)==0);
    const uint64_t from=mono_ns();
    for (int i=0;i<ROUNDS;++i) { assert(ef_put(ef_ping,1)==0); assert(ef_get(ef_pong,1,0x11,NULL,NULL)==0); }
    printf("event flag hand-over: %llu ns\n",(unsigned long long)((mono_ns()-from)/(2*ROUNDS)));
    const struct timespec nap={0,20000000};
    nanosleep(&nap,NULL);
    assert(ef_del(ef_ping)==0 && pthread_join(t,NULL)==0 && ef_del(ef_pong)==0);
}
static void load(void) {
    setup_locks();
    handover_sema();
    load_counts();
    load_cancel_delete();
    mutex_load();
    cond_load();
    event_flags();
}
int main(int argc,char **argv) {
    setup();
    if (argc>1 && !strcmp(argv[1],"--priority")) {
        /* Priority semaphores block and are woken in FIFO order. */
        uint32_t id; assert(create(&id,"priority",2,0,1,NULL)==0);
        Task a={id,1,99,5000000}; pthread_t t;
        assert(pthread_create(&t,NULL,waiter,&a)==0); enrolled(id,1);
        assert(signal_sem(id,1)==0);
        assert(pthread_join(t,NULL)==0 && a.result==0);
        puts("PASS: priority semaphore wait"); return 0;
    }
    if (argc>1 && !strcmp(argv[1],"--concurrency")) concurrency();
    else if (argc>1 && !strcmp(argv[1],"--cancel-delete")) cancellation();
    else if (argc>1 && !strcmp(argv[1],"--load")) load();
    else { lifecycle(); concurrency(); cancellation(); load(); }
    printf("PASS: semaphore contracts (TLG_DIRECT_WAIT=%s)\n",getenv("TLG_DIRECT_WAIT") ? getenv("TLG_DIRECT_WAIT") : "0");
    return 0;
}
