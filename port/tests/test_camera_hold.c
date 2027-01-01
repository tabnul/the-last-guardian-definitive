/* Camera auto-center off (src/camera_hold.h): the stubs' own machine code, run on a made-up camera.
 * Needs a CPU with AVX, as the game does; without it the test is skipped. */
#define _GNU_SOURCE   /* MAP_ANONYMOUS under -std=c11 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include "../src/camera_hold.h"

static unsigned char camera[0x2800], input[0x20], orbit[0x80];
static volatile unsigned char auto_center;
static unsigned char *stub, *focus, *level, *reset, *follow, *obstacle, *near_by, *squeeze, *aim, *after;
static const float step = 1.0f / 60.0f;

static void put_float(unsigned char *at, float value) { memcpy(at, &value, 4); }

static int expired;                                     /* the game went on as for a wait that has run out */

/* The wait left (cam+0x2748) after one pass of the code. */
static float pass(float wait, float turn_speed, float yaw_range) {
    float now, zero = -1.0f; unsigned way = 0;
    put_float(camera + 0x2748, wait); put_float(input + 4, turn_speed); put_float(orbit + 0x44, yaw_range);
    __asm__ volatile("pushq %%r15\n\tpushq %%rbx\n\tmovq %[cam], %%r15\n\tleaq 0x2748(%%r15), %%rbx\n\t"
                     "movss (%%rbx), %%xmm0\n\txorps %%xmm1, %%xmm1\n\tmovss (%[dt]), %%xmm2\n\tcall *%[code]\n\t"
                     "popq %%rbx\n\tpopq %%r15\n\tmovss %%xmm1, (%[zero])"
                     : "=a"(way) : [cam] "D"(camera), [dt] "S"(&step), [code] "d"(stub), [zero] "c"(&zero)
                     : "xmm0", "xmm1", "xmm2", "cc", "memory");
    assert(zero == 0.0f);                               /* the game reads it afterwards */
    memcpy(&now, camera + 0x2748, 4);
    assert(way == 1 || way == 2); expired = way == 2;
    return now;
}

static unsigned char notice[0x200];
static struct { const char *text; uint64_t rest[3]; } names[3];

/* The focus flags the game goes on with (ecx) for a focus of this name. */
static unsigned look(const char *name, unsigned flags, float turn_speed) {
    const unsigned number = 2; uint64_t cam = (uint64_t)camera, got = 0, rdx = 0x1122334455667788ull;
    names[number].text = name; memcpy(notice + 0x13c, &number, 4); memcpy(notice + 0x24, &flags, 4);
    put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%r13\n\tmovq %[cam], %%r13\n\tcall *%[code]\n\tpopq %%r13"
                     : "=a"(got), "=c"(flags), "+d"(rdx) : [cam] "D"(cam), [code] "S"(focus) : "cc", "memory");
    assert(got == (uint64_t)notice && rdx == 0x1122334455667788ull);   /* rax: the focus; rdx as it was */
    return flags;
}

/* 1 when the game goes on bringing the view down, 0 when it leaves the view as it is. */
static int brought_down(float turn_speed) {
    const unsigned speed = 0x40000000u; uint64_t got = 0, rcx = 0x1122334455667788ull;
    memcpy(notice + 0x5c, &speed, 4); put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%r12\n\tmovq %[cam], %%r12\n\tcall *%[code]\n\tpopq %%r12"
                     : "=a"(got), "+c"(rcx) : [cam] "D"(camera), [code] "S"(level), "a"(notice) : "xmm4", "cc", "memory");
    assert(rcx == 0x1122334455667788ull);
    if (got == (uint64_t)notice) return 0;              /* nothing of the replaced code has run */
    assert(got == speed);
    return 1;
}

/* Where the game goes on for these marks: 0 its own test for the place, 1 the reset, 2 behind the reset. */
static int reset_way(unsigned marks, int focus_there, unsigned focus_marks, unsigned mode, float turn_speed) {
    static unsigned char target[0x600], frame[0x200]; unsigned way = 9; uint64_t rax = marks;
    const unsigned char *at = focus_there ? target : NULL;
    memcpy(camera + 0x2170, &at, sizeof at); at = frame; memcpy(camera + 0x28, &at, sizeof at);
    target[0x588] = (unsigned char)focus_marks; memcpy(frame + 0x18c, &mode, 4); put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%r14\n\tmovq %[cam], %%r14\n\tcall *%[code]\n\tpopq %%r14"
                     : "+a"(rax), "=d"(way) : [cam] "D"(camera), [code] "S"(reset) : "rcx", "cc", "memory");
    if (way != 2) assert(rax == (marks & 0x100));       /* the game reads it again in the reset */
    return (int)way;
}

/* 1 when the game goes on turning the camera after the boy. */
static int follows(unsigned marks, float turn_speed) {
    unsigned char taken = 2; uint64_t rax = 0x1122334455667788ull;
    camera[0x2441] = (unsigned char)marks; put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%r15\n\tmovq %[cam], %%r15\n\tcall *%[code]\n\tsetne %[taken]\n\tpopq %%r15"
                     : "+a"(rax), [taken] "=&b"(taken) : [cam] "D"(camera), [code] "S"(follow) : "cc", "memory");
    assert(rax == 0x1122334455667788ull);
    return taken;
}

/* 1 when the game marks an obstacle, to swing the camera around it. */
static int marks_obstacle(unsigned steered, float turn_speed) {
    camera[0x2200] = (unsigned char)steered; camera[0x2442] = 0x41; put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%r13\n\tmovq %[cam], %%r13\n\tcall *%[code]\n\tpopq %%r13"
                     : : [cam] "D"(camera), [code] "S"(obstacle) : "rax", "cc", "memory");
    assert((camera[0x2442] & ~2) == 0x41);              /* the other marks stay */
    return camera[0x2442] >> 1 & 1;
}

/* 1 when the game goes on with its check (7: near_by, 8: squeeze), 0 when it is skipped. */
static int checks_near(unsigned config, unsigned steered, float turn_speed) {
    uint64_t rax = 0; unsigned char on;
    camera[0x2200] = (unsigned char)steered; put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%rbx\n\tpushq %%r12\n\tmovq %[cam], %%rbx\n\tmovq %[cfg], %%r12\n\tcall *%[code]\n\t"
                     "setne %[on]\n\tpopq %%r12\n\tpopq %%rbx"
                     : "+a"(rax), [on] "=c"(on) : [cam] "D"(camera), [cfg] "d"(&config), [code] "S"(near_by) : "cc", "memory");
    return on;
}
static int checks_squeeze(unsigned steered, float turn_speed) {
    uint64_t rax = 0, cfg = 0x1122334455667788ull;
    camera[0x2200] = (unsigned char)steered; memcpy(camera + 0x2128, &cfg, 8); put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%rbx\n\tmovq %[cam], %%rbx\n\tcall *%[code]\n\tpopq %%rbx"
                     : "+a"(rax) : [cam] "D"(camera), [code] "S"(squeeze) : "rcx", "cc", "memory");
    return rax == cfg;
}

/* 1 when the game aims the view at a focus of this name; before: the marks it had. */
static int aims(const char *name, unsigned before, float turn_speed) {
    const unsigned number = 2; uint64_t rax = (uint64_t)notice, rcx = 0x1122334455667788ull, rdx = 0x99aabbccddeeff00ull;
    names[number].text = name; memcpy(notice + 0x13c, &number, 4);
    camera[0x2431] = (unsigned char)before; put_float(input + 4, turn_speed);
    __asm__ volatile("pushq %%r13\n\tmovq %[cam], %%r13\n\tcall *%[code]\n\tpopq %%r13"
                     : "+a"(rax), "+c"(rcx), "+d"(rdx) : [cam] "D"(camera), [code] "S"(aim) : "cc", "memory");
    assert(rax == (uint64_t)notice && rcx == 0x1122334455667788ull && rdx == 0x99aabbccddeeff00ull);
    assert((camera[0x2431] & ~8u) == (before & ~8u));   /* the other marks stay */
    return camera[0x2431] >> 3 & 1;
}

int main(void) {
    if (!__builtin_cpu_supports("avx")) { printf("camera hold: skipped (no AVX)\n"); return 0; }
#ifdef _WIN32
    stub = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    assert(stub);
#else
    stub = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stub != MAP_FAILED);
#endif
    after = stub + 2048; *after = 0xc3;   /* where the game goes on: ret */
    for (unsigned i = 1; i < 3; ++i) {                  /* mov eax, i; ret */
        const unsigned char way[] = {0xb8, (unsigned char)i, 0, 0, 0, 0xc3};
        memcpy(after + 192 + 16 * i, way, sizeof way);
    }
    assert(camera_hold_stub(stub, &auto_center, (uintptr_t)after + 224, (uintptr_t)after + 208) - stub <= CAMERA_HOLD_STUB_MAX);
    const unsigned char *block = input; memcpy(camera + 0x20f8, &block, sizeof block);
    focus = stub + CAMERA_HOLD_STUB_MAX;
    assert(camera_focus_stub(focus, &auto_center, (uintptr_t)names, (uintptr_t)after) - focus <= CAMERA_HOLD_STUB_MAX);
    level = focus + CAMERA_HOLD_STUB_MAX; after[64] = 0xc3;
    assert(camera_level_stub(level, &auto_center, (uintptr_t)after + 64, (uintptr_t)after) - level <= CAMERA_HOLD_STUB_MAX);
    reset = level + CAMERA_HOLD_STUB_MAX;
    for (unsigned i = 0; i < 3; ++i) {                  /* mov edx, i; ret */
        const unsigned char way[] = {0xba, (unsigned char)i, 0, 0, 0, 0xc3};
        memcpy(after + 128 + 16 * i, way, sizeof way);
    }
    assert(camera_reset_stub(reset, &auto_center, (uintptr_t)after + 144, (uintptr_t)after + 160,
                             (uintptr_t)after + 128) - reset <= CAMERA_HOLD_STUB_MAX);
    follow = reset + CAMERA_HOLD_STUB_MAX;
    assert(camera_follow_stub(follow, &auto_center, (uintptr_t)after) - follow <= CAMERA_HOLD_STUB_MAX);
    obstacle = follow + CAMERA_HOLD_STUB_MAX;
    assert(camera_obstacle_stub(obstacle, &auto_center, (uintptr_t)after) - obstacle <= CAMERA_HOLD_STUB_MAX);
    near_by = obstacle + CAMERA_HOLD_STUB_MAX;
    assert(camera_near_stub(near_by, &auto_center, (uintptr_t)after) - near_by <= CAMERA_HOLD_STUB_MAX);
    squeeze = near_by + CAMERA_HOLD_STUB_MAX;
    assert(camera_squeeze_stub(squeeze, &auto_center, (uintptr_t)after, (uintptr_t)after) - squeeze <= CAMERA_HOLD_STUB_MAX);
    aim = squeeze + CAMERA_HOLD_STUB_MAX;
    assert(camera_aim_stub(aim, &auto_center, (uintptr_t)names, (uintptr_t)after) - aim <= CAMERA_HOLD_STUB_MAX);
    block = notice; memcpy(camera + 0x21c0, &block, sizeof block);
    block = orbit; memcpy(camera + 0x20e0, &block, sizeof block);

    auto_center = 1;                                    /* as the game: the wait runs in every camera */
    assert(pass(0.5f, 120.0f, 180.0f) == 0.5f - step);
    assert(pass(0.5f, 0.0f, 90.0f) == 0.5f - step && !expired);
    assert(pass(0.0f, 120.0f, 180.0f) == 0.0f && expired);
    assert(pass(-0.01f, 120.0f, 180.0f) == -0.01f && expired);

    auto_center = 0;
    float wait = 0.5f;
    for (int i = 0; i < 100000; ++i) wait = pass(wait, 120.0f, 185.3f);
    assert(wait == 0.5f);                               /* the camera stays, however long */
    assert(pass(0.01f, 120.0f, 180.0f) == 0.01f);       /* switched off at the end of a wait */
    assert(pass(0.5f, 30.0f, 360.0f) == 0.5f && !expired);
    assert(pass(0.0f, 120.0f, 180.0f) == 0.5f && !expired);    /* switched off after the wait, or after a load */
    assert(pass(-0.01f, 120.0f, 185.0f) == 0.5f && !expired);
    assert(pass(-0.01f, 0.0f, 360.0f) == -0.01f && expired);   /* no camera input, a limited turn */
    assert(pass(0.0f, 120.0f, 179.0f) == 0.0f && expired);
    assert(pass(0.5f, 0.0f, 180.0f) == 0.5f - step);    /* no camera input: the game's own way */
    assert(pass(0.5f, -0.0f, 180.0f) == 0.5f - step);
    assert(pass(0.5f, 120.0f, 179.0f) == 0.5f - step);  /* a limited turn: the same */
    assert(pass(0.5f, 120.0f, 0.0f) == 0.5f - step);

    auto_center = 1;                                    /* switched back while the game runs */
    assert(pass(wait, 120.0f, 180.0f) == 0.5f - step);
    assert(look("game.Idle", 0x23, 120.0f) == 0x23);    /* the focus: as the game */
    assert(look("s02_TricosCave.TC_CommonTricoNotice", 5, 120.0f) == 5);

    assert(brought_down(120.0f) && brought_down(0.0f));
    assert(reset_way(0x8040, 1, 8, 0, 120.0f) == 0 && reset_way(0x8140, 1, 0, 0, 120.0f) == 1);
    assert(reset_way(0x100, 0, 0, 0, 0.0f) == 1 && reset_way(0, 0, 0, 0, 0.0f) == 0);
    assert(follows(0x04, 120.0f) && follows(0xff, 0.0f) && !follows(0xfb, 120.0f));
    assert(marks_obstacle(1, 120.0f) && marks_obstacle(0, 120.0f) && marks_obstacle(3, 0.0f));
    assert(checks_near(7, 1, 120.0f) && !checks_near(6, 1, 120.0f) && checks_squeeze(1, 120.0f));

    assert(aims("game.Idle", 0x45, 120.0f) && aims("s02_TricosCave.TC_CommonTricoNotice", 0, 120.0f) && aims(NULL, 0, 0.0f));

    auto_center = 0;                                    /* no turn up/down (4) or sideways (8) */
    assert(look("game.Idle", 0x23, 120.0f) == 0x2f);
    assert(look("s02_TricosCave.TC_CommonTricoNotice", 5, 120.0f) == 0xd);
    assert(look("s04_FirstAntenna.GazeTricoTreesRoad", 0, 120.0f) == 0xc);
    assert(look("game.TricoEat", 1, 120.0f) == 0xd);
    assert(look(NULL, 1, 120.0f) == 0xd);
    assert(look("game.GazeTrico", 0x21, 120.0f) == 0x21);              /* the player's own look */
    assert(look("game.GazeTricoSwim", 0x21, 120.0f) == 0x21);
    assert(look("game.GestureGazeTrico", 0x21, 120.0f) == 0x21);
    assert(look("game.GestureStartGazeTrico", 0x21, 120.0f) == 0x21);
    assert(look("game.Idle", 0x23, 0.0f) == 0x23);      /* no camera input: the game's own way */
    assert(!brought_down(120.0f));                      /* a view that looks up stays */
    assert(brought_down(0.0f) && brought_down(-0.0f));
    assert(reset_way(0, 1, 8, 0, 120.0f) == 2);         /* a new place */
    assert(reset_way(0x8140, 1, 0xf7, 0, 120.0f) == 2); /* a new staged focus, no cut */
    assert(reset_way(0x100, 0, 8, 0, 30.0f) == 2 && reset_way(0x100, 1, 8, 4, 30.0f) == 2);
    assert(reset_way(0x100, 1, 8, 0, 120.0f) == 1);     /* a cut to the view of the focus */
    assert(reset_way(0x100, 1, 0, 0, 0.0f) == 1 && reset_way(0, 1, 0, 0, -0.0f) == 0);
    assert(!follows(0x04, 120.0f) && !follows(0xff, 30.0f) && !follows(0xfb, 120.0f));
    assert(follows(0x04, 0.0f) && follows(0x04, -0.0f) && !follows(0xfb, 0.0f));
    assert(!marks_obstacle(1, 120.0f) && !marks_obstacle(3, 30.0f));
    assert(marks_obstacle(2, 120.0f));                  /* not steered by the player: the game's own way */
    assert(marks_obstacle(1, 0.0f) && marks_obstacle(3, -0.0f));
    assert(!checks_near(7, 1, 120.0f) && !checks_near(7, 3, 30.0f) && !checks_squeeze(1, 120.0f) && !checks_squeeze(3, 30.0f));
    assert(checks_near(7, 2, 120.0f) && checks_near(7, 1, 0.0f) && checks_near(7, 3, -0.0f) && !checks_near(6, 2, 120.0f));
    assert(checks_squeeze(2, 120.0f) && checks_squeeze(1, 0.0f) && checks_squeeze(3, -0.0f));
    assert(!aims("game.Idle", 0xff, 120.0f) && !aims("game.TricoEat", 0, 30.0f) && !aims(NULL, 8, 120.0f));
    assert(!aims("s02_TricosCave.TC_CommonTricoNotice", 0x4d, 120.0f) && !aims("s04_FirstAntenna.GazeTricoTreesRoad", 8, 120.0f));
    assert(aims("game.GazeTrico", 0x45, 120.0f) && aims("game.GazeTricoSwim", 0, 120.0f));   /* the player's own look */
    assert(aims("game.GestureGazeTrico", 0, 120.0f) && aims("game.GestureStartGazeTrico", 0, 120.0f));
    assert(aims("game.Idle", 0, 0.0f) && aims("game.Idle", 0, -0.0f));   /* no camera input: the game's own way */
    printf("camera hold: ok\n");
    return 0;
}
