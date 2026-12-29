/* System services contracts: the menu button, PlayGo, trophies. */
#undef NDEBUG /* the checks are asserts; release builds define NDEBUG */
#include "../src/runtime_services.c"
#include <assert.h>
#ifdef _WIN32 /* no setenv/unsetenv; an empty value removes the variable */
#define setenv(name, value, overwrite) _putenv_s(name, value)
#define unsetenv(name) _putenv_s(name, "")
#endif

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) { (void)table; (void)count; (void)nid; return 0; }
int64_t runtime_file_open(const char *path, int flags, int mode) { (void)path; (void)flags; (void)mode; return -1; }
int64_t runtime_file_read(int fd, void *buffer, uint64_t size) { (void)fd; (void)buffer; (void)size; return -1; }
int64_t runtime_file_close(int fd) { (void)fd; return 0; }
/* Trophy set: none loaded (no trophy file), nothing unlocked. */
const char *runtime_file_user_dir(void) { return "."; }
void tlggpu_trophy_setup(const void *trp, uint64_t trp_size, const void *npbind, uint64_t npbind_size, const char *store, int language) {
    (void)trp; (void)trp_size; (void)npbind; (void)npbind_size; (void)store; (void)language;
}
int tlggpu_trophy_unlock(int id, int *platinum) { (void)id; if (platinum) *platinum=-1; return 0; }
void tlggpu_trophy_flags(uint32_t flags[4]) { memset(flags,0,4*sizeof flags[0]); }
int tlggpu_trophy_next_locked(void) { return -1; }
int tlggpu_trophy_count(void) { return 0; }

int main(void) {
    /* A menu preference, not a global gameplay remap. Invalid/unset keeps Cross. */
    int enter;
    unsetenv("TLG_MENU_CONFIRM");
    assert(system_param(1000, &enter)==0 && enter==1);
    setenv("TLG_MENU_CONFIRM", "circle", 1);
    assert(system_param(1000, &enter)==0 && enter==0);
    setenv("TLG_MENU_CONFIRM", "invalid", 1);
    assert(system_param(1000, &enter)==0 && enter==1);
    unsetenv("TLG_MENU_CONFIRM");

    /* PlayGo: everything is installed. */
    int32_t handle=0; const uint16_t chunk=0; int8_t locus=0;
    assert(playgo_init(NULL)==0 && playgo_open(&handle,NULL)==0);
    assert(playgo_locus(handle,&chunk,1,&locus)==0 && locus==3);
    assert(playgo_locus(handle,&chunk,0,&locus)==PLAYGO_BAD_SIZE && playgo_locus(handle,NULL,1,&locus)==PLAYGO_BAD_POINTER);
    assert(playgo_close(handle)==0 && playgo_close(handle)==PLAYGO_BAD_HANDLE && playgo_terminate()==0);

    /* Trophies: nothing unlocked. */
    uint32_t flags[4]={~0u,~0u,~0u,~0u}, count=7;
    assert(trophy_unlock_state(1,1,flags,&count)==0 && !flags[0] && !flags[3] && count==0);
    assert(trophy_unlock_state(1,1,NULL,&count)==TROPHY_INVALID);

    puts("services test: ok");
    return 0;
}
