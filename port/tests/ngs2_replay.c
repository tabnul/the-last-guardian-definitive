/* SPDX-License-Identifier: GPL-2.0-or-later
 * Plays a recording of the mixer's calls (TLG_NGS2_RECORD=<file> in the game) on one version of src/runtime_ngs2.c, without the game: the sound
 * as a raw float file to compare two versions with, and the time a round takes.
 *   clang -O2 -g -Isrc -I. tests/ngs2_replay.c <a runtime_ngs2.c> <LibAtrac9> -o replay
 *   replay RECORDING [OUT.f32 | -] [REPEATS]
 * The recording holds the game's sounds: it stays on this machine. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "runtime.h"

#ifndef NGS2_REPLAY_INSIDE
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) { (void)table; (void)count; (void)nid; return 0; }
typedef struct { void *buffer; uint64_t size; uint32_t waveform, channels; } RenderBuffer;
#endif
typedef struct { uint32_t data_offset, data_size, repeats, skip, samples, reserved; uint64_t user_data; } Block;

static const uint8_t *at, *end;
static void get(void *to, size_t n) { if (at + n > end) { memset(to, 0, n); at = end; } else { memcpy(to, at, n); at += n; } }
static uint32_t u32(void) { uint32_t v; get(&v, 4); return v; }
static uint64_t u64(void) { uint64_t v; get(&v, 8); return v; }

static struct { uint64_t old; uintptr_t now; } map[8192];
static unsigned mapped;
static uintptr_t now_of(uint64_t old) { for (unsigned i = mapped; i-- > 0;) if (map[i].old == old) return map[i].now; return 0; }
static void put(uint64_t old, uintptr_t now) {
    for (unsigned i = 0; i < mapped; ++i) if (map[i].old == old) { map[i].now = now; return; }
    if (mapped < 8192) { map[mapped].old = old; map[mapped++].now = now; }
}
static struct { uint64_t hash; const uint8_t *data; } wave[65536];
static const uint8_t *wave_of(uint64_t hash, const uint8_t *data) {
    uint32_t i = (uint32_t)(hash >> 16) & 65535;
    while (wave[i].data && wave[i].hash != hash) i = (i + 1) & 65535;
    if (data) { wave[i].hash = hash; wave[i].data = data; }
    return wave[i].data;
}
/* The option block as the game gave it, and what a custom rack's module points to. */
static void more_options(uint8_t *option, size_t room) {
    static uint8_t module[128] __attribute__((aligned(16)));
    uint32_t size = u32();
    if (size && size <= room) get(option, size); else at += size;
    if (u32()) { get(module, sizeof(module)); const void *p = module; memcpy(option + 0x90, &p, 8); }
}
static int compare(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

/* The ten functions; NULL: this build's own mixer. `allocator`: the game's, for a mixer that needs one. */
typedef struct { void *system_create, *system_destroy, *render, *rack_create, *rack_destroy, *voice_handle, *control, *voice_state; const void *allocator; } Mixer;
static int play(const Mixer *mixer, int argc, char **argv) {
    if (argc < 2) return puts("ngs2_replay RECORDING [OUT.f32 | -] [REPEATS]"), 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return printf("no recording %s\n", argv[1]), 1;
    fseek(f, 0, SEEK_END); size_t size = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *all = malloc(size + 64);
    if (!all || fread(all, 1, size, f) != size || (memcmp(all, "TLGNGS21", 8) && memcmp(all, "TLGNGS23", 8))) return puts("not a recording"), 1;
    fclose(f);
    const int options = all[7] == '3';
    FILE *out = argc > 2 && strcmp(argv[2], "-") ? fopen(argv[2], "wb") : NULL;
    int repeats = argc > 3 ? atoi(argv[3]) : 1;
    ABI int32_t (*system_create)(const void *, const void *, uintptr_t *) = mixer->system_create;
    ABI int32_t (*system_destroy)(uintptr_t, void *) = mixer->system_destroy;
    ABI int32_t (*render)(uintptr_t, const RenderBuffer *, uint32_t) = mixer->render;
    ABI int32_t (*rack_create)(uintptr_t, uint32_t, const void *, const void *, uintptr_t *) = mixer->rack_create;
    ABI int32_t (*rack_destroy)(uintptr_t, void *) = mixer->rack_destroy;
    ABI int32_t (*voice_handle)(uintptr_t, uint32_t, uintptr_t *) = mixer->voice_handle;
    ABI int32_t (*control)(uintptr_t, const void *) = mixer->control;
    static uint8_t sound[8][1 << 16] __attribute__((aligned(64)));
    static double ms[1 << 20];
    /* NGS2_REPLAY_STATES=<rounds>: every so many rounds the sampler voices that play (rack's voice number: flags, frames decoded) */
    ABI int32_t (*voice_state)(uintptr_t, void *, uint64_t) = mixer->voice_state;
    static uintptr_t known[4096]; const char *every_text = getenv("NGS2_REPLAY_STATES"); const size_t every = every_text ? (size_t)atoi(every_text) : 0; memset(known, 0, sizeof(known));
    for (int pass = 0; pass < repeats; ++pass) {
        size_t rounds = 0; uint64_t controls = 0; double control_ns = 0;
        uint64_t hash = 1469598103934665603u;
        at = all + 8; end = all + size; mapped = 0;
        uintptr_t systems[16]; unsigned system_count = 0;
        while (at < end) {
            char tag; get(&tag, 1);
            struct timespec a, b;
            if (tag == 'S') {
                uint64_t old = u64(); static uint8_t option[8192] __attribute__((aligned(16))); uint32_t v; memset(option, 0, sizeof(option));
                v = u32(); memcpy(option + 0x1c, &v, 4); v = u32(); memcpy(option + 0x20, &v, 4); v = u32(); memcpy(option + 0x24, &v, 4);
                if (options) more_options(option, sizeof(option));
                uintptr_t s = 0; int32_t e = system_create(option, mixer->allocator, &s); if (e) printf("system: 0x%08x\n", (unsigned)e); put(old, s);
                if (system_count < 16) systems[system_count++] = s;
            } else if (tag == 'K') {
                uint64_t s = u64(), old = u64(); uint32_t id = u32(), v; static uint8_t option[8192] __attribute__((aligned(16))); memset(option, 0, sizeof(option));
                v = u32(); memcpy(option + 0x20, &v, 4); v = u32(); memcpy(option + 0x28, &v, 4); v = u32(); memcpy(option + 0x2c, &v, 4);
                if (options) more_options(option, sizeof(option));
                uintptr_t r = 0; int32_t e = rack_create(now_of(s), id, option, mixer->allocator, &r); if (e) printf("rack 0x%x: 0x%08x\n", (unsigned)id, (unsigned)e); put(old, r);
            } else if (tag == 'X') { rack_destroy(now_of(u64()), NULL);
            } else if (tag == 'Y') { uintptr_t s = now_of(u64()); for (unsigned i = 0; i < system_count; ++i) if (systems[i] == s) systems[i] = 0; system_destroy(s, NULL);
            } else if (tag == 'C') {
                uint64_t rack = u64(); uint32_t index = u32(), length;
                uintptr_t voice = 0; voice_handle(now_of(rack), index, &voice);
                int is_sampler = 0;
                while (at < end && (length = u32()) != 0) {
                    static uint8_t block[65536 + 16] __attribute__((aligned(16)));
                    uint32_t id = u32(); uint16_t size16 = (uint16_t)length;
                    memset(block, 0, 64); memcpy(block, &size16, 2); memcpy(block + 4, &id, 4); get(block + 8, length - 8);
                    if (id == 0x10000000) is_sampler = 1;
                    if (is_sampler && index < 4096) known[index] = voice;
                    static float levels[64]; static uint8_t points[16 * 12]; static Block blocks[64];
                    int sampler = 1;
                    if (id == 0x1) { uint32_t n = u32(); get(levels, n * 4u); const void *p = n ? levels : NULL; memcpy(block + 16, &p, 8); }
                    else if (id == 0x5) { uint64_t r = u64(); uint32_t i = u32(); uintptr_t d = 0; if (r) voice_handle(now_of(r), i, &d); memcpy(block + 16, &d, 8); }
                    else if (id == 0x7 || id == 0x10000008 || id == 0x20000004) continue;   /* guest callback, guest user FX: code of the game */
                    else if (id == 0x10000006 && sampler) { uint32_t n = u32(); get(points, n * 12u); const void *p = n ? points : NULL; memcpy(block + 16, &p, 8); }
                    else if (id == 0x10000001 && sampler) {
                        /* the mixer adds data + offset: each block's own bytes are named by an offset from a base of its own, one call a block */
                        uint32_t n = u32(), one = 1;
                        for (uint32_t i = 0; i < n; ++i) {
                            get(&blocks[i], sizeof(Block));
                            uint64_t h = u64(); uint32_t bytes = u32(), fresh = u32();
                            if (fresh) { wave_of(h, at); at += bytes; }
                            const uint8_t *data = wave_of(h, NULL); Block b = blocks[i]; b.data_offset = 0;
                            static Block given; given = b; const Block *g = &given;
                            memcpy(block + 8, &data, 8); memcpy(block + 20, &one, 4); memcpy(block + 24, &g, 8);
                            if (data) control(voice, block);
                        }
                        ++controls;
                        continue;
                    }
                    clock_gettime(CLOCK_MONOTONIC, &a); control(voice, block); clock_gettime(CLOCK_MONOTONIC, &b);
                    control_ns += (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec); ++controls;
                }
            } else if (tag == 'R') {
                uintptr_t s = now_of(u64()); uint32_t n = u32(); RenderBuffer buffers[8];
                for (uint32_t i = 0; i < n; ++i) { RenderBuffer r = {NULL, 0, 0, 0}; r.size = u64(); r.waveform = u32(); r.channels = u32(); if (i < 8) { r.buffer = sound[i]; buffers[i] = r; } }
                if (n > 8) n = 8;
                clock_gettime(CLOCK_MONOTONIC, &a); render(s, buffers, n); clock_gettime(CLOCK_MONOTONIC, &b);
                if (rounds < sizeof(ms) / sizeof(*ms)) ms[rounds++] = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) * 1e-6;
                if (every && !pass && !(rounds % every)) {
                    printf("STATE %.2f", (double)rounds * 256 / 48000);
                    for (unsigned i = 0; i < 4096; ++i) if (known[i]) {
                        uint8_t state[0x60] = {0}; uint32_t flags; uint64_t frames; voice_state(known[i], state, 0x30); memcpy(&flags, state, 4); memcpy(&frames, state + 0x10, 8);
                        if (flags) printf(" %u:%x:%llu", i, (unsigned)flags, (unsigned long long)frames);
                    }
                    printf("\n");
                }
                for (uint32_t i = 0; i < n; ++i) {
                    if (out && !pass) fwrite(buffers[i].buffer, 1, buffers[i].size, out);
                    for (uint64_t k = 0; k < buffers[i].size; k += 4) { uint32_t w; memcpy(&w, (uint8_t *)buffers[i].buffer + k, 4); hash = (hash ^ w) * 1099511628211u; }
                }
            } else { printf("unknown record 0x%02x at %zu\n", (unsigned char)tag, (size_t)(at - all)); return 1; }
        }
        for (unsigned i = 0; i < system_count; ++i) if (systems[i]) system_destroy(systems[i], NULL);
        double sum = 0; for (size_t i = 0; i < rounds; ++i) sum += ms[i];
        if (!rounds) return puts("no rounds"), 1;
        qsort(ms, rounds, sizeof(*ms), compare);
        printf("%zu rounds: mean %.4f ms, median %.4f, 99 %% %.4f, longest %.4f | %llu settings, %.0f ns each | sound %016llx\n", rounds, sum / (double)rounds,
               ms[rounds / 2], ms[rounds * 99 / 100], ms[rounds - 1], (unsigned long long)controls, controls ? control_ns / (double)controls : 0, (unsigned long long)hash);
    }
    if (out) fclose(out);
    return 0;
}
#ifndef NGS2_REPLAY_INSIDE
int main(int argc, char **argv) {
    const Mixer own = {runtime_ngs2_function("sceNgs2SystemCreateWithAllocator"), runtime_ngs2_function("sceNgs2SystemDestroy"), runtime_ngs2_function("sceNgs2SystemRender"),
                       runtime_ngs2_function("sceNgs2RackCreateWithAllocator"), runtime_ngs2_function("sceNgs2RackDestroy"), runtime_ngs2_function("sceNgs2RackGetVoiceHandle"),
                       runtime_ngs2_function("sceNgs2VoiceControl"), runtime_ngs2_function("sceNgs2VoiceGetState"), NULL};
    return play(&own, argc, argv);
}
#endif
