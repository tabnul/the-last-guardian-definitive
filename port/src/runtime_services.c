/* System services for an offline, single-user console:
 *   - one local user (id 1) who is logged in but not signed in to PSN;
 *   - network cable unplugged: NetCtl disconnected, sockets unavailable;
 *   - the whole package is installed (PlayGo reports every chunk local).
 * Every entry here is an explicit contract; unknown functions still stop. */
#define _GNU_SOURCE
#include "runtime.h"
#include "platform/switches.h"
#include "platform/settings/runtime_menu.h"
#include "app/tlggpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#define USER_ID 1
#define ORBIS_OK 0
#define USER_INVALID_ARGUMENT ((int32_t)0x80960005)
#define SYSTEM_PARAMETER ((int32_t)0x80A10003)
#define NET_CTL_NOT_CONNECTED ((int32_t)0x80412108)
#define NET_CTL_INVALID_ADDR ((int32_t)0x80412107)
#define NET_ENETUNREACH ((int32_t)0x80410133)
#define NET_EINVAL ((int32_t)0x80410116)
#define PLAYGO_BAD_HANDLE ((int32_t)0x80B20009)
#define PLAYGO_BAD_POINTER ((int32_t)0x80B2000A)
#define PLAYGO_BAD_SIZE ((int32_t)0x80B2000B)
#define PLAYGO_BAD_CHUNK ((int32_t)0x80B2000C)
#define TROPHY_INVALID ((int32_t)0x80551604)

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int next_id=1;
static int new_id(void) { pthread_mutex_lock(&lock); int id=next_id++; pthread_mutex_unlock(&lock); return id; }
static void note(const char *what) { printf("Runtime: %s\n",what); }

/* ---- UserService ---- */
static ABI int32_t user_initialize(const void *params) { (void)params; note("UserService initialized (user 1 logged in)"); return 0; }
static ABI int32_t user_initial(int32_t *id) { if (!id) return USER_INVALID_ARGUMENT; *id=USER_ID; return 0; }

/* ---- SystemService ---- */
static int language(void) { const char *v=switch_raw(TLG_LANGUAGE); return v ? atoi(v) : 1; }
static ABI int32_t system_param(int32_t id,int32_t *value) {
    if (!value) return SYSTEM_PARAMETER;
    switch (id) {
    case 1: *value=language(); break;           /* language (1 = English US, 8 = Russian) */
    case 2: *value=1; break;                    /* date format DD/MM/YYYY */
    case 3: *value=1; break;                    /* 24-hour clock */
#ifdef _WIN32
    case 4: *value=(int32_t)(compat_utc_offset(time(NULL))/60); break;
#else
    case 4: { time_t now=time(NULL); struct tm t; localtime_r(&now,&t); *value=(int32_t)(t.tm_gmtoff/60); break; }
#endif
    case 5: *value=0; break;                    /* summer time */
    case 7: *value=0; break;                    /* parental level off */
    case 1000: *value=menu_circle_confirm() ? 0 : 1; break; /* menu enter button */
    default: fprintf(stderr,"STOP: unsupported system parameter %d\n",id); exit(21);
    }
    return 0;
}
static ABI int32_t system_status(unsigned char *status) {
    if (!status) return SYSTEM_PARAMETER;
    memset(status,0,12); /* event_num=0, no overlay, foreground, normal CPU mode */
    return 0;
}
static ABI int32_t hide_splash(void) { note("SystemService: splash screen hidden"); return 0; }

/* ---- NetCtl / Net: no network ---- */
static int32_t net_errno;
static ABI int32_t net_init(void) { return 0; }
static ABI int32_t net_term(void) { return 0; }
static ABI int32_t *net_errno_loc(void) { return &net_errno; }
static ABI int32_t net_unreachable(void) { net_errno=51; return NET_ENETUNREACH; }
static ABI int32_t net_epoll_create(const char *name,int flags) { (void)name; (void)flags; return new_id(); }
static ABI int32_t net_epoll_destroy(int id) { (void)id; return 0; }
static ABI int32_t net_resolver_create(const char *name,int pool,int flags) { (void)name; (void)pool; (void)flags; return new_id(); }
static ABI int32_t net_resolver_destroy(int id) { (void)id; return 0; }
static ABI uint16_t net_htons(uint16_t v) { return htons(v); }
static ABI uint16_t net_ntohs(uint16_t v) { return ntohs(v); }
static ABI int32_t net_pton(int af,const char *src,void *dst) {
    if (af!=2) { net_errno=47; return NET_EINVAL; }
    return inet_pton(AF_INET,src,dst);
}
static ABI int32_t netctl_state(int32_t *state) { if (!state) return NET_CTL_INVALID_ADDR; *state=0; return 0; }
static ABI int32_t netctl_info(int code,void *info) { (void)code; (void)info; return NET_CTL_NOT_CONNECTED; }
static ABI int32_t ok_void(void) { return 0; }

/* ---- Common dialogs: the game only starts the library ---- */
static ABI int32_t common_init(void) { return 0; }

/* ---- Trophies (issue #60): kept in user/trophies.txt, pop-up and list in the in-game menu ----
 * The trophy file (/app0/sce_sys/trophy/trophy00.trp, also inside a .zar) goes to the GPU side
 * once, at the first context. TLG_TROPHY_TEST=next (or a trophy number, 1 = the first) unlocks
 * one 20 s later through the same path, into user/trophies_test.txt: the real list stays clean. */
static void *read_guest_file(const char *path,uint64_t *size) {
    *size=0;
    int64_t fd=runtime_file_open(path,0,0);
    if (fd<0) return NULL;
    uint64_t cap=1<<16, used=0;
    unsigned char *data=malloc(cap);
    while (data) {
        if (used==cap) {
            unsigned char *bigger=realloc(data,cap*2);
            if (!bigger) { free(data); data=NULL; break; }
            data=bigger; cap*=2;
        }
        int64_t n=runtime_file_read((int)fd,data+used,cap-used);
        if (n<=0) break;
        used+=(uint64_t)n;
    }
    runtime_file_close((int)fd);
    *size=data ? used : 0;
    return data;
}
static int trophy_report(int id,const char *how,int32_t *platinum) {
    int plat=-1;
    int fresh=tlggpu_trophy_unlock(id,&plat);
    printf("Runtime: trophy %d unlocked%s%s\n",id,how,fresh ? "" : " (already unlocked)");
    if (platinum) *platinum=plat; /* as a console: the platinum id when this unlock earned it, else -1 */
    return fresh;
}
static void *trophy_test_thread(void *arg) {
    int id=(int)(intptr_t)arg;
    struct timespec wait={20,0};
    nanosleep(&wait,NULL);
    if (id<0) id=tlggpu_trophy_next_locked();
    if (id<0) printf("Trophies: test unlock: every trophy is unlocked already\n");
    else trophy_report(id," (test)",NULL);
    return NULL;
}
static void trophy_setup(void) {
    const char *test=switch_raw(TLG_TROPHY_TEST);
    char store[1024];
    snprintf(store,sizeof(store),"%s/%s",runtime_file_user_dir(),test && *test ? "trophies_test.txt" : "trophies.txt");
    uint64_t trp_size=0, np_size=0;
    void *trp=read_guest_file("/app0/sce_sys/trophy/trophy00.trp",&trp_size);
    void *np=read_guest_file("/app0/sce_sys/npbind.dat",&np_size);
    if (!trp) printf("Trophies: no sce_sys/trophy/trophy00.trp in the game files: unlocks are kept, no icons\n");
    tlggpu_trophy_setup(trp,trp_size,np,np_size,store,language());
    free(trp); free(np);
    if (test && *test) {
        intptr_t id=strcmp(test,"next")==0 ? -1 : atoi(test)-1;
        pthread_t thread;
        if (id>=-1 && pthread_create(&thread,NULL,trophy_test_thread,(void *)id)==0) pthread_detach(thread);
    }
}
static pthread_once_t trophy_once=PTHREAD_ONCE_INIT;
static ABI int32_t trophy_context(int32_t *ctx,int32_t user,uint32_t label,uint64_t options) {
    (void)user; (void)label; (void)options;
    if (!ctx) return TROPHY_INVALID;
    pthread_once(&trophy_once,trophy_setup);
    *ctx=new_id(); return 0;
}
static ABI int32_t trophy_handle(int32_t *handle) { if (!handle) return TROPHY_INVALID; *handle=new_id(); return 0; }
static ABI int32_t trophy_register(int32_t ctx,int32_t handle,uint64_t options) { (void)ctx; (void)handle; (void)options; return 0; }
static ABI int32_t trophy_unlock(int32_t ctx,int32_t handle,int32_t id,int32_t *platinum) {
    (void)ctx; (void)handle;
    pthread_once(&trophy_once,trophy_setup);
    trophy_report(id,"",platinum);
    return 0;
}
/* The unlocked ones from user/trophies.txt (128-trophy flag set), as a console would report. */
static ABI int32_t trophy_unlock_state(int32_t ctx,int32_t handle,uint32_t *flags,uint32_t *count) {
    if (!flags || !count) return TROPHY_INVALID;
    if (ctx<=0 || handle<=0) return TROPHY_INVALID;
    pthread_once(&trophy_once,trophy_setup);
    uint32_t bits[4];
    tlggpu_trophy_flags(bits);
    memcpy(flags,bits,16);
    *count=(uint32_t)tlggpu_trophy_count(); /* trophies in the set (0 without the file, as before) */
    return 0;
}

/* ---- PlayGo: fully installed package ---- */
static int playgo_handle, playgo_chunks=-1;
static ABI int32_t playgo_init(const void *params) {
    (void)params;
    int fd=(int)runtime_file_open("/app0/sce_sys/playgo-chunk.dat",0,0);
    unsigned char header[12];
    /* Without playgo-chunk.dat (FTP dumps do not expose it) every chunk id the game asks for is
     * reported installed: The Last Guardian maps its 12 archives to chunks 0..26. */
    playgo_chunks=256;
    if (fd>=0) {
        if (runtime_file_read(fd,header,sizeof(header))==sizeof(header)) playgo_chunks=header[10]|header[11]<<8;
        runtime_file_close(fd);
    }
    printf("Runtime: PlayGo initialized; %d chunks, all installed locally\n",playgo_chunks);
    return 0;
}
static ABI int32_t playgo_open(int32_t *handle,const void *param) {
    (void)param;
    if (!handle) return PLAYGO_BAD_POINTER;
    playgo_handle=1; *handle=1; return 0;
}
static ABI int32_t playgo_locus(int32_t handle,const uint16_t *ids,uint32_t count,int8_t *loci) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!ids || !loci) return PLAYGO_BAD_POINTER;
    if (!count) return PLAYGO_BAD_SIZE;
    for (uint32_t i=0;i<count;++i) {
        if (ids[i]>=playgo_chunks) return PLAYGO_BAD_CHUNK;
        loci[i]=3; /* LocalFast */
    }
    return 0;
}
static ABI int32_t playgo_close(int32_t handle) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    playgo_handle=0; return 0;
}
static ABI int32_t playgo_terminate(void) { playgo_handle=0; return 0; }

/* ---- DiscMap: the game is fully installed, no disc bitmap exists ---- */
#define DISC_MAP_NO_BITMAP ((int32_t)0x81100004)
static ABI int32_t discmap_on_hdd(const char *path,int64_t offset,int64_t size,int32_t *result) {
    (void)path; (void)offset; (void)size; (void)result; return DISC_MAP_NO_BITMAP;
}

static const RuntimeExport exports[]={
    {"sceUserServiceInitialize",user_initialize},
    {"sceUserServiceGetInitialUser",user_initial},
    {"sceSystemServiceParamGetInt",system_param}, {"sceSystemServiceGetStatus",system_status},
    {"sceSystemServiceHideSplashScreen",hide_splash},
    {"sceNetInit",net_init}, {"sceNetTerm",net_term}, {"sceNetErrnoLoc",net_errno_loc},
    {"sceNetEpollCreate",net_epoll_create}, {"sceNetEpollDestroy",net_epoll_destroy},
    {"sceNetResolverCreate",net_resolver_create}, {"sceNetResolverDestroy",net_resolver_destroy},
    {"sceNetHtons",net_htons}, {"sceNetNtohs",net_ntohs},
    {"sceNetInetPton",net_pton},
    {"sceNetSocket",net_unreachable}, {"sceNetConnect",net_unreachable}, {"sceNetBind",net_unreachable},
    {"sceNetListen",net_unreachable}, {"sceNetAccept",net_unreachable}, {"sceNetSend",net_unreachable},
    {"sceNetRecv",net_unreachable},
    {"sceNetSetsockopt",net_unreachable},
    {"sceNetShutdown",net_unreachable},
    {"sceNetSocketClose",net_unreachable},
    {"sceNetEpollControl",net_unreachable}, {"sceNetEpollWait",net_unreachable},
    {"sceNetResolverStartNtoa",net_unreachable},
    {"sceNetCtlGetState",netctl_state}, {"sceNetCtlGetInfo",netctl_info},
    {"sceNpSetNpTitleId",ok_void},
    {"sceCommonDialogInitialize",common_init},
    {"sceNpTrophyCreateContext",trophy_context}, {"sceNpTrophyCreateHandle",trophy_handle},
    {"sceNpTrophyRegisterContext",trophy_register}, {"sceNpTrophyUnlockTrophy",trophy_unlock},
    {"sceNpTrophyGetTrophyUnlockState",trophy_unlock_state},
    {"scePlayGoInitialize",playgo_init}, {"scePlayGoOpen",playgo_open},
    {"scePlayGoGetLocus",playgo_locus},
    {"scePlayGoClose",playgo_close}, {"scePlayGoTerminate",playgo_terminate},
    {"sceDiscMapIsRequestOnHDD",discmap_on_hdd},
};
uintptr_t runtime_services_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
