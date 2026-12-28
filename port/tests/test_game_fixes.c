/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The game fixes (src/game_fixes.c) on the game's own code: each corrected place runs for real, with the values of a
 * made-up case, in the untouched image (the fault shows) and in the corrected one (it does not).
 * Needs the prepared game file: argv[1] or out/eboot.elf; without it the test is skipped. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include "game_fixes.h"
#include "gpu/native/native_game_fixes.h"

#define ABI __attribute__((sysv_abi))
enum { RAX, RBX, RCX, RDX, RSI, RDI, RBP, RSP, R8, R9, R10, R11, R12, R13, R14, R15 };
typedef struct { uint64_t r[16]; union { float f[4]; uint32_t u[4]; } x[16]; } Regs;
Regs guest;                       /* the registers a piece of game code starts with and ends with */
uint64_t host_rsp, guest_start;
uint32_t guest_stop;
extern ABI void guest_run(void);
extern const unsigned char guest_exit_0[], guest_exit_1[], guest_exit_2[], guest_exit_3[];
#define XMMS(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15)
#define LOAD_X(n) "movups xmm" #n ", [rip + guest + 128 + 16 * " #n "]\n"
#define SAVE_X(n) "movups [rip + guest + 128 + 16 * " #n "], xmm" #n "\n"
#define GPRS(M) M(rbx, 1) M(rcx, 2) M(rdx, 3) M(rsi, 4) M(rdi, 5) M(rbp, 6) M(r8, 8) M(r9, 9) M(r10, 10) M(r11, 11) \
    M(r12, 12) M(r13, 13) M(r14, 14) M(r15, 15) M(rax, 0) M(rsp, 7)
#define LOAD_R(name, n) "mov " #name ", [rip + guest + 8 * " #n "]\n"
#define SAVE_R(name, n) "mov [rip + guest + 8 * " #n "], " #name "\n"
#define EXIT(n) ".globl guest_exit_" #n "\nguest_exit_" #n ":\nmov dword ptr [rip + guest_stop], " #n "\njmp guest_leave\n"
__asm__(".intel_syntax noprefix\n.text\n.globl guest_run\nguest_run:\n"
        "push rbx\npush rbp\npush r12\npush r13\npush r14\npush r15\nmov [rip + host_rsp], rsp\nvzeroupper\n"
        XMMS(LOAD_X) GPRS(LOAD_R) "jmp qword ptr [rip + guest_start]\n"
        EXIT(0) EXIT(1) EXIT(2) EXIT(3)
        "guest_leave:\n" GPRS(SAVE_R) XMMS(SAVE_X)
        "vzeroupper\nmov rsp, [rip + host_rsp]\npop r15\npop r14\npop r13\npop r12\npop rbp\npop rbx\nret\n"
        ".att_syntax prefix\n");

enum { BASE = 0x1000000, EXTRA = 0x10000 };
static uint64_t image_size;
static unsigned char *before, *after, *img;   /* img: the one in use */
static unsigned tests, wrong;
static _Alignas(64) unsigned char frame[0x8000], stack[0x8000], heap[0x20000];

static unsigned char *game(uint32_t address) { return img + (address - BASE); }
static uint64_t at(const void *p) { return (uint64_t)(uintptr_t)p; }
static void put64(void *p, uint64_t v) { memcpy(p, &v, 8); }
static void put32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static void putf(void *p, float v) { memcpy(p, &v, 4); }
static uint32_t get32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static float getf(const void *p) { float v; memcpy(&v, p, 4); return v; }
static uint32_t bits(float v) { return get32(&v); }
#define F(offset) (frame + 0x4000 + (offset))   /* [rbp + offset] */
#define S(offset) (stack + 0x4000 + (offset))   /* [rsp + offset] */
#define H(n) (heap + (n) * 0x2000)              /* objects */

/* Every object and register to a pattern first: a value the test forgot shows. */
static void clean(void) {
    memset(frame, 0, sizeof(frame)); memset(stack, 0, sizeof(stack)); memset(heap, 0, sizeof(heap));
    for (unsigned i = 0; i < 16; ++i) {
        guest.r[i] = 0x1111111100000000ull * (i + 1) + i;
        for (unsigned k = 0; k < 4; ++k) guest.x[i].f[k] = 1000.0f * (float)i + (float)k;
    }
    guest.r[RBP] = at(F(0)); guest.r[RSP] = at(S(0));
}
/* Runs from `start` until one of up to four places; the number of that place. */
static unsigned run(uint32_t start, unsigned count, const uint32_t *stops) {
    const unsigned char *exits[4] = {guest_exit_0, guest_exit_1, guest_exit_2, guest_exit_3};
    unsigned char *relay = img + image_size + tlg_game_fixes_block_size(), saved[4][5];
    for (unsigned i = 0; i < count; ++i) {
        unsigned char *stop = game(stops[i]), *r = relay + i * 16;
        const int32_t relative = (int32_t)(r - (stop + 5));
        memcpy(r, "\xff\x25\0\0\0\0", 6); put64(r + 6, at(exits[i]));
        memcpy(saved[i], stop, 5);
        stop[0] = 0xe9; memcpy(stop + 1, &relative, 4);
    }
    guest_start = at(game(start));
    guest_run();
    for (unsigned i = count; i-- > 0;) memcpy(game(stops[i]), saved[i], 5);
    return guest_stop;
}
#define RUN(start, ...) run(start, sizeof((uint32_t[]){__VA_ARGS__}) / 4, (uint32_t[]){__VA_ARGS__})
/* Calls a whole function: it returns to a place in the image we stop at. */
static void call(uint32_t function) { put64(S(0), at(game(0x01000000))); RUN(function, 0x01000000); }
static void replace(uint32_t function, const void *with) { memcpy(game(function), "\xff\x25\0\0\0\0", 6); put64(game(function) + 6, at(with)); }

static void check(int good, const char *what) {
    ++tests;
    if (!good) { ++wrong; printf("WRONG (%s): %s\n", img == before ? "game as it is" : "corrected", what); }
}
static int close_to(float a, float b) { return fabsf(a - b) <= 1e-3f * (1.0f + fabsf(b)); }
/* The value the corrected game must have; the untouched one must not (it is a fault there). */
#define FIXED(condition, what) do { const int is_ = (condition); check(img == after ? is_ : !is_, what); } while (0)
#define SAME(condition, what) check(condition, what)

static ABI float host_atan2(float y, float x) { return atan2f(y, x); }
static ABI float host_fsin(float x, uint32_t quarter) { return sinf(x + (float)quarter * 1.57079633f); }
static uint64_t freed[4]; static unsigned frees;
static ABI void host_delete(void *p) { freed[frees++ & 3] = at(p); }
static ABI void host_delete_array(void *p) { freed[frees++ & 3] = at(p) | 1; }
static ABI void host_append(unsigned char *array, uint32_t count) { put32(array + 8, get32(array + 8) + count); }

static void soldier_pieces(void) {
    /* 0150db00: smallest and largest x (and z) over the pieces */
    clean(); RUN(0x0150dda9, 0x0150ddb1);
    float low = 3.4028235e38f, high = guest.x[0].f[0];
    for (int i = 0; i < 3; ++i) {
        static const float x[3] = {-7.0f, 4.0f, -2.0f};
        clean(); guest.x[0].f[0] = x[i]; guest.x[1].f[0] = x[i]; putf(F(-0x38), high); putf(F(-0x58), high);
        RUN(0x0150defe, 0x0150df1a);
        high = getf(F(-0x38)); low = fminf(low, x[i]);
        check(getf(F(-0x58)) == high, "soldier pieces: z as x");
    }
    FIXED(high == 4.0f && low == -7.0f, "soldier pieces: largest x");
}
static void freemove_reverse(void) {
    /* 014430f0: a point 3 along the walking direction (-n) from the base */
    clean();
    const float n[3] = {0.6f, 0.0f, 0.8f}, base[3] = {10, 20, 30};
    for (int i = 0; i < 3; ++i) { guest.x[i].f[0] = n[i]; guest.x[8 + i].f[0] = -n[i]; guest.x[11 + i].f[0] = -3.0f * n[i]; }
    guest.x[4].f[0] = base[0]; guest.x[3].f[0] = base[2]; putf(H(0) + 0x124, base[1]); guest.r[RDX] = at(H(0));
    put64(H(1), at(H(2))); put64(game(0x069ac2c0), at(H(1))); guest.r[R8] = 0;
    RUN(0x01443792, 0x014437ef);
    FIXED(close_to(guest.x[1].f[0], base[0] - 1.8f) && close_to(guest.x[0].f[0], base[2] - 2.4f) && close_to(guest.x[2].f[0], base[1]), "free move: point on the edge");
    clean();                                    /* forwards nothing changes */
    for (int i = 0; i < 3; ++i) { guest.x[i].f[0] = guest.x[8 + i].f[0] = n[i]; guest.x[11 + i].f[0] = 3.0f * n[i]; }
    guest.x[4].f[0] = base[0]; guest.x[3].f[0] = base[2]; guest.r[RDX] = at(H(0)); guest.r[R8] = 0; put64(H(1), at(H(2)));
    RUN(0x01443792, 0x014437ef);
    SAME(close_to(guest.x[1].f[0], base[0] + 1.8f), "free move forwards");
    put64(game(0x069ac2c0), 0);
}
static void bird_gaze(void) {
    clean();
    guest.r[RCX] = bits(204.0f); guest.r[RAX] = bits(103.0f); guest.x[1].f[0] = 10.0f; guest.x[0].f[0] = 0; guest.r[R13] = at(H(0));
    putf(F(-0xd0), 100.0f); putf(F(-0xcc), 5.0f); putf(F(-0xc8), 200.0f);
    RUN(0x0154be58, 0x0154bec3);
    FIXED(close_to(guest.x[0].f[0], sqrtf(50.0f)), "bird: distance to the player");
    SAME(getf(H(0) + 0x440) == 103.0f && getf(H(0) + 0x444) == 10.0f && getf(H(0) + 0x448) == 204.0f, "bird: the point stored");
}
static void layer_order(void) {
    clean(); guest.r[R15] = at(H(0)); put32(F(-0x144), 2); put32(F(-0x148), 1);
    for (int i = 0; i < 3; ++i) { put64(H(0) + 0x38 * i + 0x18, at(H(1) + 0x200 * i)); put32(H(1) + 0x200 * i + 0x160, 70 + (uint32_t)i); }
    RUN(0x01e06a66, 0x01e06a80);
    FIXED((uint32_t)guest.r[RSI] == 72, "layers: own key");
    SAME((uint32_t)guest.r[RAX] == 1, "layers: eax");
}
static void generator_release(void) {
    clean(); guest.r[R15] = at(H(0)); put64(H(0) + 0x88, 0x1234);
    RUN(0x01bc4a66, 0x01bc4a6d);
    SAME(guest.r[R14] == 0x1234, "generator: the object"); FIXED(get64(H(0) + 0x88) == 0, "generator: forgotten");
}
static void eye_cone(void) {
    for (int i = 0; i < 4; ++i) {
        clean(); putf(F(-0xc0), i & 1 ? 0.3f : 0.8f); guest.x[0].f[0] = 0.5f;      /* angle, limit */
        const unsigned where = i < 2 ? RUN(0x0218ffc1, 0x0218ffd3, 0x021901d5) : RUN(0x0242e1f1, 0x0242e203, 0x0242e405);
        FIXED(where == (i & 1u), i & 1 ? "eye: inside the limit" : "eye: beyond the limit");
    }
}
static void face_pose(void) {
    static const uint32_t start[2] = {0x02192634, 0x024307a4}, stop[2] = {0x02192671, 0x024307e1};
    static const float in[3] = {-0.75f, -1.0f, -3.0f}, out[3] = {0.5f, 1.0f, 1.0f};
    for (int f = 0; f < 2; ++f) for (int i = 0; i < 3; ++i) {
        clean(); guest.x[4].f[0] = in[i]; RUN(start[f], stop[f]);
        FIXED(close_to(guest.x[0].f[0], out[i]), "face: share of the second pose");
    }
}
static void gaze_ease(void) {
    clean(); guest.r[RCX] = at(H(0)); putf(H(0) + 0x14, 0.03f); guest.r[R12] = at(H(1)); guest.x[0].f[0] = 0.2f;
    FIXED(RUN(0x0222ff80, 0x0222ffa5, 0x0222ffae) == 0 && close_to(guest.x[3].f[0], 0.24f), "gaze: eased on");
    clean(); guest.r[RCX] = at(H(0)); putf(H(0) + 0x14, 0.03f); guest.r[R12] = at(H(1)); guest.x[0].f[0] = 0.99f;
    SAME(RUN(0x0222ff80, 0x0222ffa5, 0x0222ffae) == 1, "gaze: held at 1");
}
static void wall_lift(void) {
    const float limit = 2.0f;
    for (int i = 0; i < 4; ++i) {
        static const float distance[4] = {0.0f, 0.5f, 1.9f, 2.0f};
        clean(); putf(F(-0xa8), distance[i] + 0.75f); putf(F(-0xc4), 0.5f); putf(F(-0xc8), 0.25f); guest.x[3].f[0] = 1.0f;
        guest.r[R14] = at(H(0)); put64(H(0) + 0x128, at(H(1))); put64(H(1) + 8, at(H(2))); putf(H(2) + 0x1e0, limit);
        replace(0x024bda08, host_fsin);
        const unsigned where = RUN(0x021c6370, 0x021c6426, 0x021c6440);
        const float want = -limit / 4 * (1 - sinf(distance[i] / limit * 1.57079633f));
        if (i == 0) SAME(where == 0 && close_to(guest.x[0].f[0], want), "wall: at 0");
        else if (i == 3) FIXED(where == 1, "wall: at the limit nothing");
        else FIXED(where == 0 && close_to(guest.x[0].f[0], want), "wall: falls off with the distance");
    }
}
static void foot_ground(void) {
    /* both feet, frame by frame: the shared stored name is updated with the first foot */
    static const uint32_t name[5] = {7, 7, 9, 9, 9}; uint32_t shared = 7; unsigned replanted[5][2];
    for (int f = 0; f < 5; ++f) for (int foot = 0; foot < 2; ++foot) {
        clean(); guest.r[R12] = shared; guest.r[RBX] = name[f]; guest.r[R13] = at(H(0)); put64(S(0xa0), (uint64_t)foot);
        replanted[f][foot] = RUN(0x020eef4b, 0x020eef50, 0x020eefc0); shared = name[f];
        SAME(guest.r[R12] == (foot ? name[f] : f ? name[f - 1] : 7) && (uint32_t)guest.r[RBX] == name[f], "feet: names kept");
    }
    SAME(!replanted[1][0] && !replanted[1][1] && replanted[2][0] && !replanted[3][0] && !replanted[4][1], "feet: first foot, no change");
    FIXED(replanted[2][1], "feet: second foot sees the change"); SAME(!replanted[3][1], "feet: once");
}
static void call_hands(void) {
    float seen[2];
    for (int hand = 0; hand < 2; ++hand) {
        clean(); put64(F(-0xe8), (uint64_t)hand); guest.x[1].f[0] = hand ? 5.0f : 3.0f; guest.r[RAX] = 77; guest.r[RCX] = 88;
        RUN(0x01ff989e, 0x01ff98a6); SAME(guest.r[RAX] == 77 && guest.r[RCX] == 88 && guest.r[RSP] == at(S(0)), "hands: registers");
    }
    for (int hand = 0; hand < 2; ++hand) {
        clean(); put64(F(-0xe8), (uint64_t)hand); guest.x[4].f[0] = 2.0f; guest.r[RAX] = 77; guest.r[RCX] = 88;
        RUN(0x01ff96c1, 0x01ff96c9); seen[hand] = guest.x[4].f[0]; SAME(guest.r[RAX] == 77 && guest.r[RCX] == 88, "hands: registers");
    }
    SAME(seen[1] == 10.0f, "hands: second"); FIXED(seen[0] == 6.0f, "hands: first keeps its own");
}
static void spring_limit(void) {
    for (int beyond = 0; beyond < 2; ++beyond) {
        clean(); guest.r[RDI] = at(H(0)); guest.r[RSI] = at(H(1)); guest.r[RDX] = at(H(2)); guest.r[RCX] = at(H(3));
        const float offset[3] = {beyond ? 30.0f : 0.3f, beyond ? 40.0f : 0.4f, 0.0f}, limit = 5.0f;
        for (int i = 0; i < 3; ++i) putf(H(1) + 4 * i, offset[i]);
        putf(H(3) + 4, 0.1f); putf(H(3) + 12, 1.0f);
        guest.x[0].f[0] = 0.9f; guest.x[1].f[0] = 0.1f; guest.x[2].f[0] = limit; guest.x[3].f[0] = 1.0f;
        call(0x0207f680);
        const float x = getf(H(1)), y = getf(H(1) + 4), z = getf(H(1) + 8), length = sqrtf(x * x + y * y + z * z);
        if (beyond) FIXED(close_to(length, limit) && close_to(x / y, 0.75f) && x > 0, "spring: at the limit in its own direction");
        else SAME(length > 0.3f && length < 0.6f, "spring: inside the limit");
    }
}
static void body_ik_blend(void) {
    static const unsigned to[3] = {0x5b0, 0x5e8, 0x620};
    for (unsigned b = 0; b < 2; ++b) {
        const unsigned from = b ? 0x640 : 0x660;
        clean(); guest.r[RBX] = at(H(0)); guest.r[R12] = at(H(1)); guest.x[3].f[0] = 0.25f; guest.x[2].f[0] = 0.75f;
        for (int i = 0; i < 3; ++i) { putf(H(1) + to[i] + from, 4.0f + (float)i); putf(H(1) + to[i] + from + 0x5d0, 8.0f + (float)i); }
        if (b) RUN(0x0239ba74, 0x0239ba94); else RUN(0x0205fbb4, 0x0205fbd4);
        FIXED(close_to(getf(H(0) + 0x5b0), 7.0f) && close_to(getf(H(0) + 0x5e8), 8.0f), "body: the two values"); SAME(close_to(getf(H(0) + 0x620), 9.0f), "body: the next value");
    }
}
static void aim_pitch(void) {
    static const uint32_t place[2] = {0x0236f90f, 0x01ff462f};
    for (int i = 0; i < 2; ++i) {
        clean(); replace(0x024bda18, host_atan2); guest.x[0].f[0] = 3.0f; guest.x[1].f[0] = 9.0f;   /* 3 up, 3 away */
        RUN(place[i], place[i] + 5); FIXED(close_to(guest.x[0].f[0], 0.7853982f), "aim: 45 degrees");
    }
}
static void ragdoll_chain(void) {
    clean(); put64(S(0x260), at(H(0))); put64(S(0x58), at(H(1) + 0x30)); guest.r[R15] = 3; guest.r[R14] = at(H(1) + 0x30 + 2 * 0x40);
    for (uint32_t i = 0; i < 4; ++i) put32(H(0) + 4 * i, 9 - i);
    for (uint32_t i = 0; i < 12; ++i) putf(H(1) + 0x40 * i, (float)i);
    RUN(0x01e27635, 0x01e2763b);
    FIXED(guest.x[0].f[0] == 7.0f && guest.r[R14] == at(H(1) + 0x30 + 7 * 0x40), "ragdoll: the chain's bone");
}
static void single_values(void) {
    clean(); guest.r[R14] = at(H(0)); guest.r[R13] = at(H(1)); putf(H(0) + 0xc8, 200.0f); putf(H(0) + 0xcc, 5.0f);
    RUN(0x0180a759, 0x0180a767); FIXED(getf(H(1) + 0x15c) == 5.0f, "chain: its own limit");
    clean(); guest.r[R15] = 1; put32(S(0x268), 4); put64(S(0x260), at(H(0)));
    for (uint32_t i = 0; i < 4; ++i) putf(H(0) + 0x20 * i + 0x10, 10.0f + (float)i);
    RUN(0x013b526f, 0x013b529e); FIXED(getf(S(0xa0)) == 11.0f, "turn: the place that passed");
    for (int ends = 0; ends < 4; ++ends) for (int later = 0; later < 2; ++later) {
        clean(); guest.r[R11] = later ? 5 : 0; guest.r[RBX] = at(H(0)); put64(H(0) + 0x238, ends & 1); put64(H(0) + 0x240, ends >> 1);
        const unsigned where = RUN(0x013bf4a8, 0x013bf4b1, 0x013bf624, 0x013bf633);
        if (ends == 3) { if (later) SAME(where == 0, "fork: a later branch"); else FIXED(where == 0, "fork: the first branch is measured"); }
        else if (later) FIXED(where == 2, "fork: a later branch without an end"); else SAME(where == 1, "fork: an only branch without an end");
    }
    clean(); guest.x[0].f[0] = 0.25f; RUN(0x01b38f92, 0x01b38f9a); FIXED(guest.x[0].f[0] == -0.75f, "edge: the limit");
    clean(); guest.r[R13] = at(H(0)); put64(H(0) + 0x638, at(H(1))); put64(H(0) + 0x640, at(H(2))); putf(H(1) + 0x330, 6.0f); putf(H(2) + 0x330, 7.0f); put64(H(0) + 0x38, at(H(3))); guest.r[RBX] = 0;
    RUN(0x0142bb37, 0x0142bb5a); FIXED(getf(F(-0x164)) == 6.0f, "path: its own length");
    clean(); guest.x[4].f[0] = 1.0f; guest.r[RAX] = at(H(0)); guest.r[RCX] = at(H(1)); putf(H(0) + 0x10, 2.0f); putf(H(1) + 0x10, 5.0f);
    RUN(0x014302a0, 0x014302a5); FIXED(guest.x[4].f[0] == 3.0f, "path: each piece's length");
    clean(); RUN(0x01b292e8, 0x01b292ed); FIXED((uint32_t)guest.r[RCX] == 0, "area: from the first direction");
}
static void fork_walk(void) {
    for (int side = 0; side < 2; ++side) {
        clean(); guest.r[RBX] = at(H(0)); put64(F(-0x128), at(H(5)));           /* the node stood on; the last candidate's far end */
        RUN(0x013c18cf, 0x013c18d6); FIXED(guest.r[RBX] == at(H(0)), "walk: the scan keeps the node");
        guest.r[RBX] = at(H(0)); guest.r[RSI] = at(H(1)); put64(H(1) + 0x238, at(side ? H(0) : H(2))); put64(H(1) + 0x240, at(side ? H(2) : H(0)));
        RUN(0x013c1903, 0x013c190a);
        FIXED(guest.r[RBX] == at(H(2)) && guest.r[RAX] == at(H(0)), "walk: on to the chosen edge's other end");
        SAME(guest.r[RCX] == at(side ? H(0) : H(2)), "walk: rcx");
    }
}
static void run_to_item(void) {
    for (int trico = 0; trico < 2; ++trico) {
        clean(); guest.r[trico ? RAX : R15] = at(H(0)); guest.r[RDI] = at(H(1)); guest.r[RSI] = at(H(2)); putf(H(2) + 8, 1.0f); replace(0x024bda08, host_fsin);
        static const float forward[4] = {0, 0, 1, 0}; memcpy(game(0x068358a0), forward, 16);
        putf(H(0) + 0x11c, 1.0f); putf(H(0) + 0x144, 0.70710678f); putf(H(0) + 0x14c, 0.70710678f);   /* a quarter turn about y in the world */
        for (int i = 0; i < 3; ++i) guest.x[i].f[0] = 40.0f + 13.0f * (float)i;      /* the place, taken for angles */
        if (trico) RUN(0x0146344d, 0x01463452); else RUN(0x0146b6d8, 0x0146b6dd);
        FIXED(close_to(getf(H(1)), 1.0f) && close_to(getf(H(1) + 4), 0.0f) && close_to(getf(H(1) + 8), 0.0f), "item: the direction looked at");
    }
}
static void fish(void) {
    clean(); guest.r[R13] = at(H(0)); putf(H(0) + 0x10, 12.0f); guest.r[RSI] = 1; RUN(0x01567e0b, 0x01567f3e); FIXED(guest.x[12].f[0] == 12.0f, "fish: size of the only area");
    clean(); guest.r[R13] = at(H(0)); putf(H(0) + 0x10, 12.0f); guest.r[RSI] = 2; RUN(0x01567e0b, 0x01567e2f); FIXED(guest.x[12].f[0] == 12.0f, "fish: size of the first area");
}
static void nearest_exclude(void) {
    for (int excluded = 0; excluded < 3; ++excluded) {
        clean(); guest.r[RSI] = at(H(0)); put64(H(0), at(H(1))); put64(H(0) + 8, at(H(2))); guest.r[RAX] = at(H(1));
        put64(H(1), at(H(3))); put32(H(1) + 8, 2); put64(H(3), at(H(4))); put64(H(3) + 8, at(H(5)));
        put64(H(2), at(H(6))); put32(H(2) + 8, excluded ? 2 : 0); put64(H(6), 1); put64(H(6) + 8, at(excluded == 1 ? H(4) : H(5)));
        guest.x[0].u[0] = 0; guest.x[1].f[0] = 3.0f;
        RUN(0x015794da, 0x015794e0);
        if (excluded == 1) FIXED(guest.x[0].f[0] > 1e38f, "nearest: the first is excluded"); else SAME(guest.x[0].f[0] == 3.0f, "nearest: the first counts");
        SAME(guest.r[RAX] == at(H(1)) && guest.r[RSI] == at(H(0)), "nearest: registers");
    }
}
static void gaze_point(void) {
    clean(); guest.r[R12] = at(H(0)); guest.r[RDX] = bits(1.0f); guest.r[RSI] = bits(2.0f); guest.x[0].f[0] = 3.0f; guest.r[RAX] = bits(4.0f);
    RUN(0x01435a1f, 0x01435a45); SAME(!memcmp(H(0) + 0x7e0, (float[]){1, 2, 3, 4}, 16), "gaze point"); FIXED(!memcmp(H(0) + 0x840, (float[]){1, 2, 3, 4}, 16), "gaze point where it is read");
    clean(); guest.r[R12] = at(H(0)); guest.x[0].f[0] = 1.0f; guest.x[1].f[0] = 2.0f; guest.x[2].f[0] = 3.0f; guest.r[R8] = bits(4.0f);
    RUN(0x01435b22, 0x01435b48); SAME(!memcmp(H(0) + 0x7e0, (float[]){1, 2, 3, 4}, 16), "gaze point 2"); FIXED(!memcmp(H(0) + 0x840, (float[]){1, 2, 3, 4}, 16), "gaze point 2 where it is read");
}
static void turns_and_curves(void) {
    /* the second piece is longer than the first: the reference stays the first */
    clean(); guest.r[RDI] = 0; guest.r[R15] = 0; guest.x[7].f[0] = 0; guest.x[6].f[0] = 2.0f; guest.x[0].f[0] = 0; SAME(RUN(0x0159a1bc, 0x0159a1ca, 0x0159a270) == 0, "turn: the first piece");
    clean(); guest.r[RDI] = 5; guest.r[R15] = 0; guest.x[7].f[0] = 2.0f; guest.x[6].f[0] = 3.0f; guest.x[0].f[0] = 0; FIXED(RUN(0x0159a1bc, 0x0159a1ca, 0x0159a270) == 1, "turn: a longer second piece");
    clean(); guest.r[RDI] = 0; guest.r[R15] = 5; guest.x[7].f[0] = 2.0f; guest.x[6].f[0] = 1.0f; guest.x[0].f[0] = 0; SAME(RUN(0x0159a1bc, 0x0159a1ca, 0x0159a270) == 1, "turn: a shorter second piece");
    clean(); guest.x[4].f[0] = 9.0f; guest.x[1].f[0] = 5.0f; FIXED(RUN(0x0159a76f, 0x0159a779, 0x0159a800) == 0, "curve: radii in front of the window");
    clean(); guest.x[4].f[0] = 9.0f; guest.x[1].f[0] = 5.0f; guest.x[2].f[0] = 1.0f; putf(F(-0x3c), 2.0f); FIXED(RUN(0x0159a7e5, 0x0159a7ec, 0x0159a7f9) == 1, "curve: not judged there");
    clean(); guest.x[4].f[0] = 4.0f; guest.x[1].f[0] = 5.0f; guest.x[2].f[0] = 1.0f; putf(F(-0x3c), 2.0f); SAME(RUN(0x0159a7e5, 0x0159a7ec, 0x0159a7f9) == 0, "curve: too tight inside it");
    clean(); guest.x[4].f[0] = 4.0f; guest.x[1].f[0] = 5.0f; guest.x[2].f[0] = 3.0f; putf(F(-0x3c), 2.0f); SAME(RUN(0x0159a7e5, 0x0159a7ec, 0x0159a7f9) == 1, "curve: wide enough");
}
static void circle_crossing(void) {
    for (int leaving = 0; leaving < 2; ++leaving) {
        const float cx = 3, cz = -2, r = 5, ox = cx + 8, oz = cz, ix = cx + 4, iz = cz, step = 4;
        clean();
        unsigned char *outer = leaving ? F(-0xb0) : F(-0x70), *inner = leaving ? F(-0x70) : F(-0xb0);
        put64(F(-0x138), at(outer)); put64(F(-0x150), at(inner)); putf(F(-0x124), step); put64(F(-0x160), at(H(1))); put64(F(-0x158), at(H(2)));
        guest.r[RCX] = bits(ix); guest.x[6].f[0] = iz; guest.x[14].f[0] = ox; guest.x[9].f[0] = oz; guest.x[15].f[0] = ox - cx; guest.x[13].f[0] = oz - cz;
        guest.x[4].f[0] = (ox - cx) * (ox - cx) + (oz - cz) * (oz - cz); guest.x[1].f[0] = r; guest.r[R13] = at(H(3)); putf(H(3), 12.0f);
        RUN(0x01b1ae27, 0x01b1afd4);
        FIXED(close_to(getf(H(1)), cx + 5) && close_to(getf(H(1) + 8), cz), "circle: the point lies on it");
        SAME(close_to(getf(H(2)), -1.0f), "circle: the direction");
        if (leaving) FIXED(close_to(getf(H(3)), 12.0f + 1.0f), "circle: the way when leaving it"); else SAME(close_to(getf(H(3)), 12.0f + 3.0f), "circle: the way when entering it");
    }
}
static void height_lerp(void) {
    clean(); guest.x[9].f[0] = 0.25f; guest.x[0].f[0] = 0.75f; RUN(0x0198e64c, 0x0198e655);
    FIXED(guest.x[11].f[0] == 0.25f && guest.x[9].f[0] == 0.75f, "height: the fractions"); SAME(guest.x[8].u[0] == 0, "height: xmm8");
}
static void colour_alpha(void) {
    for (int kind = 1; kind < 3; ++kind) {
        clean(); guest.r[RDI] = at(H(0)); guest.r[RSI] = at(H(1)); guest.r[RDX] = at(H(1) + 0x10); put64(H(0) + 0x50, at(H(2))); put64(H(0) + 0x68, at(H(3)));
        put32(H(1), (uint32_t)kind); put32(H(1) + 4, 0); putf(H(1) + 8, 0.0f);                    /* key 0 and key 1, one second apart */
        put32(H(1) + 0x10, (uint32_t)kind | 1u << 16); put32(H(1) + 0x14, 1); putf(H(1) + 0x18, 1.0f);
        put32(H(2), 0x80406020); putf(H(2) + 4, 1.0f); put32(H(2) + 8, 0x90408060); putf(H(2) + 12, 1.0f);
        put32(H(3), 0x11000000); put32(H(3) + 8, 0x22000000); guest.x[0].f[0] = 0.5f;
        call(0x01cc1db0);
        const uint32_t alpha = (uint32_t)guest.r[RAX] >> 24;
        if (kind == 2) FIXED(alpha == 0x80, "colour: alpha of a curved piece"); else SAME(alpha == 0x80, "colour: alpha of a straight piece");
    }
}
static void contact_second(void) {
    static const struct { uint32_t kind; uint64_t add; } k[6] = {{5, 0x40}, {6, 0x800}, {7, 0x200}, {8, 0x1000}, {0x1f4, 0xc0}, {3, 0}};
    for (int i = 0; i < 7; ++i) {
        clean(); put64(F(-0xb8), at(H(1))); put32(H(1) + 0x5c, 0x80000005u); put32(H(1) + 0x60, 0x90000006u); put64(H(1) + 0x68, i < 6 ? at(H(2)) : 0); if (i < 6) put32(H(2) + 0x80, k[i].kind);
        guest.r[RAX] = 1; guest.r[R10] = 2; const Regs start = guest; RUN(0x01f9852b, 0x01f98539);
        FIXED(get64(F(-0x1b0)) == 0x9000000680000005ull && get64(F(-0x1a8)) == 0xffffffff00000000ull + (i < 6 ? k[i].add : 0), "collision: the second body");
        SAME(guest.r[RDI] == start.r[RDI] && guest.r[RSI] == start.r[RSI] && guest.r[RDX] == start.r[RDX] && guest.r[RCX] == start.r[RCX], "collision: registers");
    }
}
static void spears(void) {
    static const float uv[3][2] = {{0.7f, 0.6f}, {0.4f, 0.5f}, {0.2f, 1.1f}}; static const unsigned want[3] = {1, 0, 1};
    for (int i = 0; i < 3; ++i) {
        clean(); guest.x[3].f[0] = uv[i][0]; guest.x[2].f[0] = uv[i][1]; const unsigned where = RUN(0x01aa4654, 0x01aa4662, 0x01aa4700);
        if (i == 0) FIXED(where == want[i], "spear: beside the triangle"); else SAME(where == want[i], "spear: triangle");
    }
    clean(); guest.r[RBX] = 2; guest.r[R12] = at(H(0)); put64(H(0), at(H(1))); put64(F(-0x1a0), at(H(2))); put32(H(2) + 8, 17);
    RUN(0x01aa3d50, 0x01aa3d57); FIXED((uint32_t)guest.r[RAX] == 17, "spears: the farthest"); SAME(guest.r[RCX] == at(H(1)), "spears: the list");
}
static void fades(void) {
    static const struct { uint32_t kind, key; } k[5] = {{0x44, 0x00050009}, {0x49, 0x00050009}, {0x46, 0x00050007}, {0x4c, 0x00050007}, {0x45, 0}};
    for (int i = 0; i < 5; ++i) {
        clean(); guest.r[R14] = at(H(0)); guest.r[RSI] = k[i].kind; guest.r[R12] = i == 4 ? 0x00050008 : 0x00050007; guest.r[RAX] = k[i].kind - 0x46; guest.r[RBX] = k[i].kind;
        put64(H(0) + 0x4e8, at(H(1))); put64(H(0) + 0x4c8, at(H(2)));             /* two sounds: numbers 3 and 7, the second with index 9 */
        put64(H(2) + 0x10, at(H(3))); put32(H(3) + 0x38, 3); put64(H(3), at(H(4))); put64(H(4) + 0x10, at(H(5))); put32(H(5) + 0x38, 7); put32(H(5) + 0x40, 9u << 16); put64(H(5), at(H(6)));
        const unsigned where = RUN(0x011d1443, 0x011d144a, 0x011d18c5);
        if (i == 4) { FIXED(where == 1, "fade: an unknown sound"); continue; }
        if (i < 2) FIXED(where == 0 && (uint32_t)guest.r[R12] == k[i].key, "fade: the key it is kept under"); else SAME(where == 0 && (uint32_t)guest.r[R12] == k[i].key, "fade: other kinds");
        SAME(guest.r[RCX] == at(H(1)) && (uint32_t)guest.r[RAX] == k[i].kind - 0x46, "fade: registers");
    }
    clean(); guest.r[RBX] = 0x44; FIXED(RUN(0x011d1561, 0x011d1569, 0x011d15b4) == 1, "fade: replaced once");
    clean(); guest.r[RBX] = at(H(0)); putf(H(0) + 0x3c, 0.01f); putf(H(0) + 0x38, 0.0f); putf(H(0) + 0x40, 1.0f); guest.x[3].u[0] = 0; guest.x[4].f[0] = 0.03f; putf(F(-0x160), 0.03f);
    RUN(0x011c9fe0, 0x011ca048); FIXED(close_to(getf(H(0) + 0x38), 0.02f), "fade: the rest of the step after the delay");
    clean(); guest.r[RBX] = at(H(0)); putf(F(-0x160), 0.03f); putf(F(-0x168), 0.02f); RUN(0x011ca053, 0x011ca064); FIXED(guest.x[4].f[0] == 0.03f, "fade: the next one gets the whole step");
}
static void small_ones(void) {
    clean(); guest.r[RAX] = at(H(0)); guest.r[RCX] = 3; guest.r[RDI] = at(H(1)); put32(H(1) + 0x10, 1); put32(H(0) + 3 * 8 + 8, 4); put32(H(0) + 0x30, 5); put32(H(0) + 0x34, 6);
    RUN(0x019f4073, 0x019f4078); SAME((uint32_t)guest.r[R9] == 4 && get32(H(0) + 0x30) == 5, "particles: the list"); FIXED(get32(H(0) + 0x34) == 0, "particles: the count starts at 0");
    clean(); memset(H(0) + 0xc70, 0x55, 0x40); guest.r[RSI] = at(H(0)); guest.r[RCX] = 0xe; guest.r[RBP] = at(H(0) + 0xc78 + 0xe); RUN(0x01d2ef17, 0x01d2ef48);
    FIXED(get32(H(0) + 0xc7e) == 0x55555555 && H(0)[0xc82] == 0x55 && get32(H(0) + 0xc7e + 0xe) == 0 && H(0)[0xc82 + 0xe] == 0xff, "touch: the second controller's own place");
    SAME(H(0)[0xc7c + 0xe] == 0xff && H(0)[0xc7a + 0xe] == 0 && H(0)[0xc78 + 0xe] == 0, "touch: the first finger");
    clean(); frees = 0; replace(0x024bd8a8, host_delete); replace(0x024bd9f8, host_delete_array); guest.r[R15] = at(H(0)); put64(H(0) + 8, at(H(1))); RUN(0x01f843a7, 0x01f843af);
    FIXED(frees == 2 && freed[0] == (at(H(1)) | 1) && freed[1] == at(H(0)), "mesh: list and header freed"); SAME(freed[frees - 1] == at(H(0)), "mesh: the header last");
    clean(); guest.r[RCX] = at(H(0)); guest.r[RAX] = 24; guest.r[R13] = 9; guest.r[R15] = 41; guest.r[RBX] = at(H(1)); put64(H(1) + 0xa0, 0x500000002ull);
    const unsigned where = RUN(0x01984aaa, 0x01984ab6, 0x01984ba1); SAME(get32(H(0) + 32) == 9, "timer: started again");
    FIXED(where == 1 && guest.r[RCX] + guest.r[RDX] == at(game(0x02716230)) + 41 * 32, "timer: not added twice");
    for (uint32_t i = 0; i < 260; ++i) putf(game(0x02706390) + 4 * i, (float)i);
    static const uint32_t pan[4] = {0, 0x1fff, 0x1234, 0x3f3f};
    for (int i = 0; i < 4; ++i) { clean(); guest.r[RDI] = pan[i]; call(0x011b54e0); if (i) FIXED(fabsf(guest.x[0].f[0] - (float)pan[i] / 64.0f) < 1e-3f, "pan: between two steps"); else SAME(guest.x[0].f[0] == 0.0f, "pan: 0"); }
    FIXED(!strcmp((char *)game(0x025833e1), "RBRelocater_Regist") && !strcmp((char *)game(0x02583443), "RBRelocater_AllDo") && !strcmp((char *)game(0x0258341d), "RBRelocater_Do"), "script names");
}
static void four_sided_face(void) {
    /* 0128c780 from the gathered faces to the triangle list: a triangle, a square, a flat triangle, a square */
    clean(); replace(0x0128c690, host_append);
    unsigned char *faces = H(4); static const float corner[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (uint32_t f = 0; f < 4; ++f) {
        for (int c = 0; c < 4; ++c) { putf(faces + 0x60 * f + 16 * c, corner[c][0] + 10.0f * (float)f); putf(faces + 0x60 * f + 16 * c + 8, f == 2 ? 0.0f : corner[c][1]); }
        put32(faces + 0x60 * f + 0x40, f & 1); put32(faces + 0x60 * f + 0x44, 100 + f);
    }
    put64(H(0), at(H(1))); put32(H(0) + 8, 1); put64(H(1), at(H(2))); put64(H(2) + 0x68, at(H(3))); put32(H(3) + 0xb0, 5);   /* one object */
    put64(H(5), at(faces)); put32(H(5) + 8, 4); put64(S(0x18), at(H(0))); put64(S(0x20), at(H(5)));
    put64(H(6) + 8, at(H(7))); put32(H(6) + 0x10, 2); put64(S(0x50), at(H(6)));                                              /* two triangles are there already */
    put64(S(0x88), at(H(6) + 0x100)); put64(S(0x90), at(H(6) + 0x200)); guest.r[RAX] = 1; guest.r[R13] = at(H(0));
    RUN(0x0128cbcc, 0x0128cfda);
    const uint32_t count = get32(H(6) + 0x10);
    static const float first[5][3] = {{0, 1, 1}, {10, 11, 11}, {10, 11, 10}, {30, 31, 31}, {30, 31, 30}};   /* x of the corners */
    int good = count == 7;
    for (int t = 0; t < 5 && good; ++t) for (int c = 0; c < 3; ++c) good &= getf(H(7) + 0x70 * (2 + t) + 16 * c) == first[t][c];
    for (int t = 0; t < 5 && good; ++t) good &= close_to(fabsf(getf(H(7) + 0x70 * (2 + t) + 0x34)), 1.0f) && get32(H(7) + 0x70 * (2 + t) + 0x60) == 100u + (t < 1 ? 0u : t < 3 ? 1u : 3u);
    FIXED(good, "faces: both triangles of a square, none for a flat one");
    SAME(get32(H(7)) == 0 && get32(H(7) + 0x70) == 0, "faces: the triangles before stay");
}

static unsigned char *take(size_t size) {
#ifdef _WIN32
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}
static void settings(void) {
    check(tlg_game_fix_listed(NULL, "bird-gaze") && tlg_game_fix_listed("", "bird-gaze") && !tlg_game_fix_listed("0", "bird-gaze"), "setting: all on, all off");
    check(!tlg_game_fix_listed("-gaze-ease,-bird-gaze", "bird-gaze") && tlg_game_fix_listed("-gaze-ease,-bird-gaze", "fish-radius") && tlg_game_fix_listed("-bird-gaze-x", "bird-gaze"), "setting: names left out");
}
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "out/eboot.elf";
    settings();
    FILE *f = fopen(path, "rb");
    if (!f) { printf("Game fixes: skipped, no game file %s\n", path); return wrong != 0; }
    unsigned char head[64], ph[56 * 32];
    if (fread(head, 1, 64, f) != 64 || memcmp(head, "\177ELF", 4)) { printf("Game fixes: %s is no ELF file\n", path); return 1; }
    const uint64_t table = get64(head + 32); const unsigned entries = head[56];
    fseek(f, (long)table, SEEK_SET);
    if (entries > 32 || fread(ph, 56, entries, f) != entries) return 1;
    for (int pass = 0; pass < 2; ++pass) for (unsigned i = 0; i < entries; ++i) {
        const unsigned char *p = ph + 56 * i; const uint32_t type = get32(p);
        if (type != 1 && type != 0x61000010) continue;
        const uint64_t offset = get64(p + 8), address = get64(p + 16), bytes = get64(p + 32), memory = get64(p + 40);
        if (!pass) { if (address + memory > image_size) image_size = (address + memory + 0xffff) & ~0xffffull; continue; }
        if (!before && (!(before = take(image_size + EXTRA)) || !(after = take(image_size + EXTRA)))) { printf("Game fixes: no memory\n"); return 1; }
        fseek(f, (long)offset, SEEK_SET);
        if (fread(before + address, 1, bytes, f) != bytes) { printf("Game fixes: short file\n"); return 1; }
    }
    fclose(f);
    memcpy(after, before, image_size);
    TlgGameFixReport r;
    img = after;
    /* a list that leaves one out, then a changed byte, then all */
    check(tlg_game_fixes_apply(after, image_size, after + image_size, "-bird-gaze", &r) && r.off == 1 && !r.unfit && r.on == r.fixes - 1, "one fix left out");
    check(!memcmp(game(0x0154be58), before + 0x54be58, 40) && memcmp(game(0x01bc4a66), before + 0xbc4a66, 7), "the one left out is untouched");
    memcpy(after, before, image_size); after[0x54be7c] ^= 1;
    check(tlg_game_fixes_apply(after, image_size, after + image_size, NULL, &r) && r.unfit == 1 && !strcmp(r.unfit_names, " bird-gaze") && !memcmp(after + 0x54be58, before + 0x54be58, 8), "changed bytes: the whole fix stays out");
    memcpy(after, before, image_size);
    check(tlg_game_fixes_apply(after, image_size, after + image_size, NULL, &r) && r.on == r.fixes && !r.off && !r.unfit, "all fixes fit");
    printf("Game fixes: %u of %u on (%s)\n", r.on, r.fixes, r.unfit_names);
    for (int pass = 0; pass < 2; ++pass) {
        img = pass ? after : before;
        soldier_pieces(); freemove_reverse(); bird_gaze(); layer_order(); generator_release(); eye_cone(); face_pose(); gaze_ease(); wall_lift(); foot_ground();
        call_hands(); spring_limit(); body_ik_blend(); aim_pitch(); ragdoll_chain(); single_values(); fork_walk(); run_to_item(); fish(); nearest_exclude(); gaze_point();
        turns_and_curves(); circle_crossing(); height_lerp(); colour_alpha(); contact_second(); spears(); fades(); small_ones(); four_sided_face();
    }
    printf("Game fixes: %u checks, %u wrong\n", tests, wrong);
    return wrong != 0;
}
