/* libSceSaveData: the game keeps every save in one block of "save data memory", stored in
 *   <user>/savedata/<user id>/<title id>.memory/memory.dat (param.bin beside it). */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
#define ERR_INTERNAL ((int32_t)0x809F000B)
#define ERR_MEMORY_NOT_READY ((int32_t)0x809F0012)

typedef struct {
    char title[128], subtitle[128], detail[1024];
    uint32_t user_param; int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
} Param;
typedef struct { const void *buffer; uint64_t buffer_size, data_size; uint8_t reserved[32]; } Icon;
_Static_assert(sizeof(Param)==1328,"OrbisSaveDataParam layout");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized;
static char title_id[16]="UNKNOWN";
static char memory_path[720];
static uint64_t memory_size;
static size_t memory_writes;

void runtime_savedata_configure(const char *title) {
    if (title && *title) snprintf(title_id,sizeof(title_id),"%s",title);
}

static int make_dirs(const char *path) {
    char buffer[700];
    snprintf(buffer,sizeof(buffer),"%s",path);
    for (char *p=buffer+1;*p;++p) if (*p=='/') { *p=0; mkdir(buffer,0755); *p='/'; }
    return mkdir(buffer,0755) && errno!=EEXIST ? -1 : 0;
}
static void root(int32_t user, char *out, size_t size) {
    snprintf(out,size,"%s/savedata/%d/%s",runtime_file_user_dir(),user,title_id);
}
/* Crash-safe file writes (idea from the SotC port, 8aa85a6, @Oussama268): write "<path>.tmp" in full,
 * then swap it in, so a crash or power cut leaves the old file or the new one, never half of one. */
static int replace_file(const char *from, const char *to) {
#ifdef _WIN32
    return MoveFileExA(from,to,MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH) ? 0 : -1;
#else
    return rename(from,to);
#endif
}
static int write_whole(const char *path, const void *data, size_t size) {
    char tmp[760]; snprintf(tmp,sizeof(tmp),"%s.tmp",path);
    FILE *f=fopen(tmp,"wb");
    int ok=f && fwrite(data,1,size,f)==size;
    if (f) ok=!fclose(f) && ok;
    if (ok) ok=!replace_file(tmp,path);
    if (!ok) { fprintf(stderr,"Runtime: writing %s failed: %s\n",path,strerror(errno)); remove(tmp); }
    return ok;
}
static void write_param(const char *meta, const Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    Param copy=*p; copy.mtime=time(NULL);
    write_whole(path,&copy,sizeof(copy));
}
static ABI int32_t save_initialize(const void *param) { (void)param; initialized=1; return 0; }
static ABI int32_t save_terminate(void) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    initialized=0; return 0;
}
/* SaveDataMemory: one fixed-size blob per user/title. */
static int32_t memory_setup(int32_t user, uint64_t size, const Param *param) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!size) return ERR_PARAMETER;
    char base[600], dir[640];
    root(user,base,sizeof(base));
    snprintf(dir,sizeof(dir),"%s.memory",base);
    if (make_dirs(dir)) return ERR_INTERNAL;
    pthread_mutex_lock(&lock);
    snprintf(memory_path,sizeof(memory_path),"%s/memory.dat",dir);
    FILE *f=fopen(memory_path,"r+b");
    if (!f) f=fopen(memory_path,"w+b");
    int32_t r=ERR_INTERNAL;
    if (f) {
        fseek(f,0,SEEK_END);
        if ((uint64_t)ftell(f)<size && ftruncate(fileno(f),(off_t)size)) goto done;
        memory_size=size; r=0;
    done:
        fclose(f);
    }
    if (!r && param) write_param(dir,param);
    pthread_mutex_unlock(&lock);
    if (!r) printf("Runtime: save data memory ready (%llu bytes)\n",(unsigned long long)size);
    return r;
}
/* memory.dat holds every TLG save and is written in place, piece by piece. Before the first write of
 * a new save, keep the last good file as memory.dat.prev (written whole, then swapped in), so a crash
 * halfway through a save still leaves the previous save to fall back to. Writes less than 3 s
 * apart belong to the same save and are not copied again. Caller holds the lock.
 * Idea from the SotC port's save backups (8aa85a6, @Oussama268). */
static void memory_keep_previous(void) {
    static time_t last_write;
    time_t now=time(NULL);
    int same_save=last_write && now-last_write<3;
    last_write=now;
    if (same_save) return;
    FILE *f=fopen(memory_path,"rb");
    if (!f) return;
    void *data=malloc((size_t)memory_size);
    size_t got=data ? fread(data,1,(size_t)memory_size,f) : 0;
    fclose(f);
    char prev[740]; snprintf(prev,sizeof(prev),"%s.prev",memory_path);
    if (got==memory_size) write_whole(prev,data,got);
    free(data);
}
static int32_t memory_io(void *buffer, uint64_t size, int64_t offset, int write) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer || offset<0) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    if (!memory_size) { pthread_mutex_unlock(&lock); return ERR_MEMORY_NOT_READY; }
    /* Written so a huge size or offset cannot wrap around and pass. */
    if (size>memory_size || (uint64_t)offset>memory_size-size) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
    if (write) memory_keep_previous();
    FILE *f=fopen(memory_path,"r+b");
    int32_t r=ERR_INTERNAL;
    if (f && !fseek(f,offset,SEEK_SET) &&
        (write ? fwrite(buffer,1,size,f) : fread(buffer,1,size,f))==size) r=0;
    /* fclose flushes the write: a full disk only shows up here, and the game must hear about it. */
    if (f && fclose(f) && write) r=ERR_INTERNAL;
    if (r && write) fprintf(stderr,"Runtime: save data write failed (%llu bytes at %lld): %s\n",
                            (unsigned long long)size,(long long)offset,strerror(errno));
    if (!r && write) ++memory_writes;
    pthread_mutex_unlock(&lock);
    return r;
}

/* SaveDataMemory2: struct-based arguments and a slot id.
 * Only slot 0 is stored; the game uses one 1 MiB slot plus an icon. */
typedef struct { void *buffer; uint64_t size; int64_t offset; uint8_t reserved[40]; } MemoryData;
typedef struct { uint32_t option; int32_t user; uint64_t memory_size, icon_memory_size;
                 const Param *init_param; const Icon *init_icon; uint32_t slot; uint8_t reserved[20]; } MemorySetup2;
typedef struct { uint64_t existed_size; uint8_t reserved[16]; } MemorySetupResult;
typedef struct { int32_t user; uint8_t pad[4]; MemoryData *data; Param *param; Icon *icon;
                 uint32_t slot; uint8_t reserved[28]; } MemoryGet2;
typedef struct { int32_t user; uint8_t pad[4]; const MemoryData *data; const Param *param; const Icon *icon;
                 uint32_t count, slot; uint8_t reserved[24]; } MemorySet2;
typedef struct { int32_t user; uint32_t slot, option; uint8_t reserved[28]; } MemorySync;
_Static_assert(sizeof(MemoryData)==64 && sizeof(MemorySetup2)==64 && sizeof(MemorySetupResult)==24,"memory2 layouts");
_Static_assert(sizeof(MemoryGet2)==64 && sizeof(MemorySet2)==64 && sizeof(MemorySync)==40,"memory2 layouts");

static ABI int32_t memory_setup2(const MemorySetup2 *setup, MemorySetupResult *result) {
    if (!setup || setup->slot) return ERR_PARAMETER;
    char base[600], path[700];
    root(setup->user,base,sizeof(base));
    snprintf(path,sizeof(path),"%s.memory/memory.dat",base);
    struct stat st;
    uint64_t existed=stat(path,&st) ? 0 : (uint64_t)st.st_size;
    int32_t r=memory_setup(setup->user,setup->memory_size,existed ? NULL : setup->init_param);
    if (!r && result) { memset(result,0,sizeof(*result)); result->existed_size=existed; }
    return r;
}
static ABI int32_t memory_get2(const MemoryGet2 *get) {
    if (!get || get->slot) return ERR_PARAMETER;
    if (get->param) memset(get->param,0,sizeof(*get->param));
    if (get->icon && get->icon->buffer) ((Icon *)get->icon)->data_size=0;
    return get->data ? memory_io(get->data->buffer,get->data->size,get->data->offset,0) : 0;
}
static ABI int32_t memory_set2(const MemorySet2 *set) {
    if (!set || set->slot) return ERR_PARAMETER;
    for (uint32_t i=0;set->data && i<(set->count ? set->count : 1);++i) {
        int32_t r=memory_io(set->data[i].buffer,set->data[i].size,set->data[i].offset,1);
        if (r) return r;
    }
    return 0;
}
static ABI int32_t memory_sync(const MemorySync *sync) {
    (void)sync; /* every write is flushed when its FILE is closed */
    return memory_size ? 0 : ERR_MEMORY_NOT_READY;
}

static const RuntimeExport exports[]={
    {"sceSaveDataInitialize3",save_initialize}, {"sceSaveDataTerminate",save_terminate},
    {"sceSaveDataSetupSaveDataMemory2",memory_setup2}, {"sceSaveDataGetSaveDataMemory2",memory_get2},
    {"sceSaveDataSetSaveDataMemory2",memory_set2}, {"sceSaveDataSyncSaveDataMemory",memory_sync},
};
uintptr_t runtime_savedata_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_savedata_report(void) { printf("Runtime: save data memory writes=%zu\n",memory_writes); }

