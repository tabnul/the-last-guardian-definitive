/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Mouse motion for the camera (runtime_pad.c). Kept free of SDL and the runtime so
 * tests/test_mouse_stick.c checks the math alone.
 *
 * Direct (the normal way, probe.c install_mouse_camera): mouse counts become a turn angle,
 * MOUSE_CAMERA_DEG_PER_COUNT degrees per count at sensitivity 1. Right turns right (the game's
 * yaw goes down), forward looks up (pitch goes up) unless invert_y.
 *
 * Right stick (fallback when the camera hooks are not in, e.g. another game version): the mouse
 * speed becomes a deflection. Per axis, every pad sample:
 *   1. counts and time add up until a window of MOUSE_STICK_WINDOW_S (mouse reports arrive at
 *      125-1000 Hz, the pad may be sampled faster); the speed of the window is the deflection,
 *      speed * sensitivity / MOUSE_STICK_FULL_SPEED clamped to [-1, 1];
 *   2. a moving mouse is lifted past the game's stick dead zone (MOUSE_STICK_LIFT); once it
 *      stops the deflection is exactly 0: no drift. */
#ifndef TLG_MOUSE_STICK_H
#define TLG_MOUSE_STICK_H
#include <math.h>
#include <stdint.h>

#define MOUSE_CAMERA_DEG_PER_COUNT 0.022f
#define MOUSE_STICK_FULL_SPEED 2400.0f /* counts/s for a full deflection at sensitivity 1 */
#define MOUSE_STICK_WINDOW_S 0.016f
#define MOUSE_STICK_LIFT 0.1f

typedef struct {
    float sensitivity; /* 0.05 .. 10 */
    int invert_y;
} MouseStickParams;

typedef struct {
    float acc[2], acc_t; /* counts and seconds of the current window */
    float out[2];        /* deflection, -1 .. 1, before the lift */
} MouseStick;

static inline float mouse_stick_clamp(float v, float lo, float hi) { return v<lo ? lo : v>hi ? hi : v; }

/* Direct camera: the turn (radians) for dx, dy mouse counts. */
static inline void mouse_camera_turn(const MouseStickParams *p, float dx, float dy, float *pitch, float *yaw) {
    const float k=mouse_stick_clamp(p->sensitivity,0.05f,10.0f)*MOUSE_CAMERA_DEG_PER_COUNT*(3.14159265f/180.0f);
    *yaw=-dx*k;
    *pitch=(p->invert_y ? dy : -dy)*k;
}

/* Right stick. dx, dy: mouse counts since the last call; dt: seconds since it. */
static inline void mouse_stick_update(MouseStick *s, const MouseStickParams *p, float dx, float dy, float dt) {
    if (dt>0.1f) { dx*=0.1f/dt; dy*=0.1f/dt; } /* a long gap (loading): keep the speed */
    dt=mouse_stick_clamp(dt,0.0005f,0.1f);
    s->acc[0]+=dx; s->acc[1]+=p->invert_y ? -dy : dy;
    s->acc_t+=dt;
    if (s->acc_t>=MOUSE_STICK_WINDOW_S-1e-5f) {
        const float sens=mouse_stick_clamp(p->sensitivity,0.05f,10.0f);
        for (int i=0;i<2;++i) {
            s->out[i]=mouse_stick_clamp(s->acc[i]/s->acc_t*sens/MOUSE_STICK_FULL_SPEED,-1.0f,1.0f);
            s->acc[i]=0;
        }
        s->acc_t=0;
    }
}

/* The deflection of one axis after the lift, -1 .. 1 (0 at rest). */
static inline float mouse_stick_axis(const MouseStick *s, int axis) {
    const float v=s->out[axis], a=fabsf(v);
    if (a==0.0f) return 0.0f;
    const float lifted=mouse_stick_clamp(MOUSE_STICK_LIFT+(1.0f-MOUSE_STICK_LIFT)*a,0.0f,1.0f);
    return v<0 ? -lifted : lifted;
}

/* Adds a deflection to a PS4 stick byte (128 centre, 0 left/up, 255 right/down). */
static inline uint8_t mouse_stick_add(uint8_t base, float deflection) {
    if (deflection==0.0f) return base;
    const float v=(float)base+deflection*(deflection<0 ? 128.0f : 127.0f);
    return (uint8_t)mouse_stick_clamp(roundf(v),0.0f,255.0f);
}

#endif
