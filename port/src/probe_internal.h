/* Shared between the loader (probe.c) and the game fixes (probe_fixes.c). */
#ifndef TLG_PROBE_INTERNAL_H
#define TLG_PROBE_INTERNAL_H
#include <stddef.h>
#include <stdint.h>

/* Hidden: program-internal, never exported or interposed. */
#define PROBE_SHARED __attribute__((visibility("hidden")))

typedef struct { uint64_t address, size, flags; } Segment;

PROBE_SHARED extern unsigned char *image; /* the loaded eboot; fixes address it by image offset */
PROBE_SHARED extern size_t page_size;
PROBE_SHARED void fail(const char *message);
PROBE_SHARED void *allocate(size_t size);
PROBE_SHARED void protect(void *p, size_t size, unsigned flags);
/* 1 when [address, address + bytes) lies inside one loaded segment. */
PROBE_SHARED int mapped(Segment *segments, uint64_t count, uint64_t address, uint64_t bytes);

PROBE_SHARED void install_lua_hook(Segment *segments, uint64_t count);
PROBE_SHARED void install_input_timing(Segment *segments, uint64_t count);
PROBE_SHARED void install_bind_guard(Segment *segments, uint64_t count);
PROBE_SHARED void install_async_guard(Segment *segments, uint64_t count);
PROBE_SHARED void install_async_guard_more(Segment *segments, uint64_t count);
PROBE_SHARED void install_reinit_lock(Segment *segments, uint64_t count);
PROBE_SHARED void install_trico_guard(Segment *segments, uint64_t count);
PROBE_SHARED void install_height_pull_fix(Segment *segments, uint64_t count);
PROBE_SHARED void install_slowmo_step(Segment *segments, uint64_t count);

#endif
