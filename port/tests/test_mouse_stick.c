/* Mouse motion (src/mouse_stick.h): the direct camera turn, and the right stick fallback. */
#include <assert.h>
#include <stdio.h>
#include "../src/mouse_stick.h"

static const float frame=1.0f/60.0f;
static const float lift=MOUSE_STICK_LIFT;

/* Moves the mouse at `speed` counts/s on x for `seconds`, sampled every `step`. */
static void move(MouseStick *s, const MouseStickParams *p, float speed, float seconds, float step) {
    for (float t=0; t<seconds-1e-6f; t+=step) mouse_stick_update(s,p,speed*step,0,step);
}

int main(void) {
    MouseStickParams p={1.0f,0};

    /* Direct: 1:1, the turn is the counts times the scale; right turns right (yaw down),
     * forward (dy < 0) looks up; invert flips only pitch; sensitivity scales both. */
    const float k=MOUSE_CAMERA_DEG_PER_COUNT*3.14159265f/180.0f;
    float pitch, yaw;
    mouse_camera_turn(&p,100,-40,&pitch,&yaw);
    assert(fabsf(yaw+100*k)<1e-6f && fabsf(pitch-40*k)<1e-6f);
    p.invert_y=1;
    mouse_camera_turn(&p,100,-40,&pitch,&yaw);
    assert(fabsf(yaw+100*k)<1e-6f && fabsf(pitch+40*k)<1e-6f);
    p.invert_y=0;
    p.sensitivity=3.0f;
    mouse_camera_turn(&p,-10,0,&pitch,&yaw);
    assert(fabsf(yaw-30*k)<1e-6f && pitch==0.0f);
    /* Two small moves turn as far as one big one: nothing is lost or added. */
    float a, b, c;
    mouse_camera_turn(&p,7,0,&pitch,&a);
    mouse_camera_turn(&p,13,0,&pitch,&b);
    mouse_camera_turn(&p,20,0,&pitch,&c);
    assert(fabsf(a+b-c)<1e-6f);
    p.sensitivity=1.0f;

    /* Stick: half the full speed is half a deflection (plus the lift); full speed and more clamp. */
    MouseStick s={0};
    move(&s,&p,MOUSE_STICK_FULL_SPEED*0.5f,0.1f,frame);
    assert(fabsf(mouse_stick_axis(&s,0)-(lift+(1-lift)*0.5f))<0.01f);
    move(&s,&p,MOUSE_STICK_FULL_SPEED*3.0f,0.1f,frame);
    assert(mouse_stick_axis(&s,0)==1.0f);
    move(&s,&p,-MOUSE_STICK_FULL_SPEED*3.0f,0.1f,frame);
    assert(mouse_stick_axis(&s,0)==-1.0f);
    /* Stopped: exactly 0 on the next window, no drift. */
    move(&s,&p,0,0.05f,frame);
    assert(mouse_stick_axis(&s,0)==0.0f && s.out[0]==0.0f);

    /* Sensitivity scales the speed. */
    p.sensitivity=2.0f;
    move(&s,&p,MOUSE_STICK_FULL_SPEED*0.25f,0.1f,frame);
    assert(fabsf(s.out[0]-0.5f)<0.01f);
    p.sensitivity=1.0f;

    /* Pad sampled faster than the mouse reports (1 ms samples, a report every 8 ms): the 16 ms
     * window keeps the deflection steady instead of flickering to 0 between reports. */
    s=(MouseStick){0};
    float lo=1, hi=0;
    for (int ms=0; ms<200; ++ms) {
        const float dx=ms%8==0 ? MOUSE_STICK_FULL_SPEED*0.5f*0.008f : 0.0f;
        mouse_stick_update(&s,&p,dx,0,0.001f);
        if (ms>=40) { lo=s.out[0]<lo ? s.out[0] : lo; hi=s.out[0]>hi ? s.out[0] : hi; }
    }
    assert(lo>0.4f && hi<0.6f);

    /* The smallest motion is lifted past the game's dead zone. */
    s=(MouseStick){0};
    move(&s,&p,MOUSE_STICK_FULL_SPEED*0.05f,0.1f,frame);
    assert(fabsf(mouse_stick_axis(&s,0)-(lift+(1-lift)*0.05f))<0.01f);

    /* Y: mouse down is stick down (bytes grow downwards); inverted flips it. */
    s=(MouseStick){0};
    for (int i=0;i<6;++i) mouse_stick_update(&s,&p,0,MOUSE_STICK_FULL_SPEED*frame,frame);
    assert(mouse_stick_axis(&s,1)==1.0f);
    p.invert_y=1;
    for (int i=0;i<6;++i) mouse_stick_update(&s,&p,0,MOUSE_STICK_FULL_SPEED*frame,frame);
    assert(mouse_stick_axis(&s,1)==-1.0f);
    p.invert_y=0;

    /* Bytes: centre 128, full left/up 0, full right/down 255, added to a base and clamped. */
    assert(mouse_stick_add(128,0.0f)==128 && mouse_stick_add(128,-1.0f)==0 && mouse_stick_add(128,1.0f)==255);
    assert(mouse_stick_add(200,1.0f)==255 && mouse_stick_add(128,0.5f)==192);

    /* Huge or zero time steps are clamped (pauses, two reads in the same microsecond). */
    s=(MouseStick){0};
    mouse_stick_update(&s,&p,1e6f,0,0.0f);
    mouse_stick_update(&s,&p,0,0,10.0f);
    assert(s.out[0]==0.0f || s.out[0]==1.0f);
    /* A one-second gap keeps the speed: half speed is still half a deflection. */
    s=(MouseStick){0};
    mouse_stick_update(&s,&p,MOUSE_STICK_FULL_SPEED*0.5f,0,1.0f);
    assert(fabsf(s.out[0]-0.5f)<0.01f);
    puts("PASS: mouse stick");
    return 0;
}
