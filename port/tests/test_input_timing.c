/* Hold counts at the 30 FPS pace (src/input_timing.h). */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../src/input_timing.c"

/* Feeds the game's own count (+1 per update while held) and returns the published count. */
static int32_t hold(TlgInputHold *h, uint32_t *raw, float dt) {
    ++*raw;
    return tlg_input_hold_step(h, *raw, dt);
}

/* 16 stick slots, taken by the sensors of earlier scenes: the next sensor takes over one that rests. */
static void TLG_INPUT_ABI game_update(void *sensor, float dt) {   /* the game: +1 per update while pushed (first byte) */
    (void)dt;
    unsigned char *live = (unsigned char *)sensor + TLG_INPUT_STICK_LIVE + TLG_INPUT_STICK_RUN_MAGNITUDE;
    int32_t count;
    memcpy(&count, live, 4);
    count = *(unsigned char *)sensor ? count + 1 : 0;
    memcpy(live, &count, 4);
}
static int updates_to_three(unsigned char *sensor) {
    int32_t count = 0;
    int updates = 0;
    sensor[0] = 1;
    while (count < 3) {
        tlg_input_update(sensor, 1.0f / 120.0f);
        memcpy(&count, sensor + TLG_INPUT_STICK_LIVE + TLG_INPUT_STICK_RUN_MAGNITUDE, 4);
        ++updates;
    }
    return updates;
}
static void seventeenth_sensor(void) {
    static unsigned char sensors[18][0x4000];
    tlg_input_configure(game_update);
    for (int i = 0; i < 16; ++i) assert(updates_to_three(sensors[i]) == 9);
    assert(updates_to_three(sensors[16]) == 3);                    /* all 16 in use: the game's own count */
    sensors[5][0] = 0;
    tlg_input_update(sensors[5], 1.0f / 120.0f);                   /* one lets go */
    assert(updates_to_three(sensors[17]) == 9);
    tlg_input_update(sensors[0], 1.0f / 120.0f);                   /* the others keep theirs */
    sensors[0][0] = 0;
    tlg_input_update(sensors[0], 1.0f / 120.0f);
    assert(updates_to_three(sensors[0]) == 9);
}
int main(void) {
    TlgInputHold h = {0};
    uint32_t raw = 0;
    /* 30 FPS: the game's own counts. */
    for (int32_t i = 1; i <= 100; ++i) assert(hold(&h, &raw, 1.0f / 30.0f) == i);
    /* Release resets. */
    assert(tlg_input_hold_step(&h, 0, 1.0f / 30.0f) == 0);
    raw = 0;
    /* 60 FPS: 1,1,2,2,3,3... (a press is 1 at once). */
    const int32_t sixty[] = {1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6};
    for (unsigned i = 0; i < sizeof(sixty) / sizeof(sixty[0]); ++i) assert(hold(&h, &raw, 1.0f / 60.0f) == sixty[i]);
    /* Cross >4 needs the same 133 ms at 60 FPS as 4 updates at 30 FPS: count 5 after 9 updates. */
    TlgInputHold c = {0}; uint32_t craw = 0; int updates = 0;
    while (hold(&c, &craw, 1.0f / 60.0f) <= 4) ++updates;
    assert(updates == 8);
    /* Variable frame rate (45 FPS): the count follows the elapsed time. */
    TlgInputHold v = {0}; uint32_t vraw = 0; int32_t last = 0;
    for (int i = 0; i < 45; ++i) last = hold(&v, &vraw, 1.0f / 45.0f);
    assert(last == 30);
    /* A repeated update (same raw count) or a bad dt does not age the hold. */
    TlgInputHold r = {0};
    assert(tlg_input_hold_step(&r, 1, 1.0f / 60.0f) == 1);
    assert(tlg_input_hold_step(&r, 1, 1.0f / 60.0f) == 1);
    assert(tlg_input_hold_step(&r, 2, -1.0f) == 1);
    assert(tlg_input_hold_step(&r, 3, NAN) == 1);
    assert(tlg_input_hold_step(&r, 4, INFINITY) == 1);
    /* A count that went down is a new press. */
    assert(tlg_input_hold_step(&r, 1, 1.0f) == 1);
    /* No overflow. */
    TlgInputHold big = {0};
    assert(tlg_input_hold_step(&big, 1, 1.0f) == 1);
    assert(tlg_input_hold_step(&big, 2, 3.0e38f) == INT32_MAX);
    /* Stubs: the trampoline keeps the update's first 8 bytes and returns after them. */
    unsigned char update[16] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56}, stubs[TLG_INPUT_STUB_SIZE];
    tlg_input_build_stubs(stubs, update, 0x1111, 0x2222);
    uintptr_t back; memcpy(&back, stubs + TLG_INPUT_ENTRY_SIZE + 6, 8);
    assert(!memcmp(stubs, update, 8) && back == (uintptr_t)(update + 8));
    unsigned char branch[8];
    assert(tlg_input_rel_branch(branch, 0x1000, 0x2000, sizeof(branch), 0) && branch[0] == 0xe9 && branch[7] == 0x90);
    assert(!tlg_input_rel_branch(branch, 0, (uintptr_t)1 << 40, sizeof(branch), 1));
    /* Stick runs: the game's own update (+1 while past the threshold, else 0), with our counter set before it. Returns the
     * number of updates until the run reaches 3 (ValidContinousFrame). */
    for (int rate = 0; rate < 4; ++rate) {
        static const float dts[] = {1.0f / 30.0f, 1.0f / 60.0f, 1.0f / 120.0f, 1.0f / 144.0f};
        static const int want[] = {3, 5, 9, 11}; /* 1 + 2 x (rate / 30): 66.7 ms of run time at every rate */
        TlgInputRun run = {0};
        int32_t live = 0;
        int updates = 0;
        while (live < 3) {
            live = tlg_input_run_before(&run, live, dts[rate]);
            ++live;                                   /* the game: past the threshold */
            tlg_input_run_after(&run, live, dts[rate]);
            ++updates;
            assert(updates < 100);
        }
        assert(updates == want[rate]);
        /* released: the game writes 0 and the next run starts at 1 */
        live = tlg_input_run_before(&run, live, dts[rate]);
        live = 0;
        tlg_input_run_after(&run, live, dts[rate]);
        assert(!run.active);
        live = tlg_input_run_before(&run, live, dts[rate]);
        assert(live == 0);
        ++live;
        tlg_input_run_after(&run, live, dts[rate]);
        assert(run.active && live == 1);
    }
    /* 30 FPS: exactly the game's counts (the counter is never changed). */
    TlgInputRun g = {0};
    int32_t glive = 0;
    for (int32_t i = 1; i <= 50; ++i) {
        assert(tlg_input_run_before(&g, glive, 1.0f / 30.0f) == glive);
        tlg_input_run_after(&g, ++glive, 1.0f / 30.0f);
        assert(glive == i);
    }
    /* A stick block the update did not touch keeps its time (when the counter we wrote is above 0; a 0 we wrote that stays 0
     * reads as a release, which only restarts the run at 1). */
    TlgInputRun skip = {0};
    int32_t slive = tlg_input_run_before(&skip, 0, 1.0f / 30.0f);
    tlg_input_run_after(&skip, ++slive, 1.0f / 30.0f);
    slive = tlg_input_run_before(&skip, slive, 1.0f / 30.0f);
    tlg_input_run_after(&skip, ++slive, 1.0f / 30.0f);
    const double before = skip.ticks;
    slive = tlg_input_run_before(&skip, slive, 1.0f / 30.0f);
    tlg_input_run_after(&skip, slive, 1.0f / 30.0f);    /* unchanged: not updated */
    assert(skip.active && skip.ticks == before);
    seventeenth_sensor();
    puts("input timing: ok");
    return 0;
}
