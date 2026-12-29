#define _GNU_SOURCE
#include <assert.h>
#include <unistd.h>
#include "../src/runtime_pad.c"
#ifdef _WIN32
#define setenv(name, value, overwrite) _putenv_s(name, value)
#endif

static int capture;
void tlggpu_pad_game_buttons(uint32_t buttons) { (void)buttons; }
void tlggpu_pad_kind(int xbox) { (void)xbox; }
int tlggpu_overlay_captures_input(void) { return capture; }
/* Button icons (issue #136): the device used last and the key/pad maps for the hints. */
void tlggpu_input_device(int kbm) { (void)kbm; }
void tlggpu_button_maps(const char *keys, const char *pad) { (void)keys; (void)pad; }
/* The GPU library (not linked here): on-screen notices. */
void tlggpu_overlay_notice(const char *text, float seconds) { (void)text; (void)seconds; }
/* Photo mode (GPU library) never takes the sticks here. */
static uint8_t photo_seen[4]; /* what photo mode was shown (issue 351: the player's stick, before the hand-over) */
int tlggpu_photo_takes_pad(uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry) { photo_seen[0]=lx; photo_seen[1]=ly; photo_seen[2]=rx; photo_seen[3]=ry; return 0; }
/* The window's mouse (platform/window/window.cpp), driven by the test. */
static TlgGpuMouse test_mouse;
void tlggpu_mouse_take(TlgGpuMouse *m) {
    *m=test_mouse;
    test_mouse.dx=test_mouse.dy=0; test_mouse.pressed=0;
    test_mouse.wheel_up=test_mouse.wheel_down=test_mouse.wheel_left=test_mouse.wheel_right=0;
}
static int deck_echo;
int tlggpu_deck_echo(void) { return deck_echo; }
static int rumble=1;
int tlggpu_rumble(void) { return rumble; }
static TlgGpuInputSettings test_input={1,0,1.0f,""};
void tlggpu_input_settings(TlgGpuInputSettings *s) { *s=test_input; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}

static void inject(const char *path, const char *tokens) {
    FILE *f=fopen(path,"w");
    assert(f);
    fputs(tokens,f);
    fclose(f);
    usleep(25000);
}
static PadData read_pad(void) {
    PadData d;
    assert(pad_read_state(1,&d)==0);
    return d;
}
/* One finger in the middle of the left (480) or right (1440) half of the touchpad. */
static int touch_at(const PadData *d, int x) {
    return d->touch_count==1 && d->touches[0].x==x && d->touches[0].y==471;
}
/* The rumble strength the (virtual) controller received last. */
static int rumble_low=-1, rumble_high=-1;
static bool SDLCALL take_rumble(void *data, Uint16 low, Uint16 high) {
    (void)data; rumble_low=low; rumble_high=high;
    return true;
}
static void pump(void) { SDL_UpdateJoysticks(); SDL_UpdateGamepads(); }

int main(void) {
    const char *tmp=getenv("TMPDIR") ? getenv("TMPDIR") : getenv("TEMP") ? getenv("TEMP") : "/tmp";
    char path[1024];
    snprintf(path,sizeof(path),"%s/tlg-pad-test-XXXXXX",tmp);
    int fd=mkstemp(path);
    assert(fd>=0);
    close(fd);
    setenv("TLG_PAD_FILE",path,1);
    setenv("SDL_VIDEODRIVER","dummy",1);
    /* Only the virtual test controller is a gamepad, whatever is plugged in. */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT,"0x1d50/0x6189");
    assert(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMEPAD));
    assert(pad_init()==0 && pad_open(1,0,0,NULL)==1);

    /* A click without a touch surface (Back, Tab, Backspace, the pad file) plays like a finger:
     * the touch comes first, the button CLICK_LEAD_US later, and the touch stays CLICK_TAIL_US
     * after the release. The game can act on the release of a left click with the finger still
     * down; a touch that appears and vanishes with the button is ignored. */
    inject(path,"cross l3 touchpad_left");
    PadData data=read_pad();
    assert((data.buttons & (BTN_CROSS|BTN_L3))==(BTN_CROSS|BTN_L3));
    assert(!(data.buttons & BTN_TOUCHPAD) && touch_at(&data,480));
    usleep(60000);
    data=read_pad();
    assert((data.buttons & BTN_TOUCHPAD) && touch_at(&data,480));
    usleep(60000);
    inject(path,"");
    data=read_pad();
    assert(data.buttons==0 && touch_at(&data,480)); /* released: the finger lingers */
    usleep(220000);
    data=read_pad();
    assert(data.buttons==0 && data.touch_count==0);

    /* A tap shorter than the lead still clicks, for CLICK_HOLD_US. */
    inject(path,"touchpad_right");
    data=read_pad();
    assert(!(data.buttons & BTN_TOUCHPAD) && touch_at(&data,1440));
    inject(path,"");
    data=read_pad();
    assert(!(data.buttons & BTN_TOUCHPAD) && touch_at(&data,1440));
    usleep(60000);
    data=read_pad();
    assert((data.buttons & BTN_TOUCHPAD) && touch_at(&data,1440));
    usleep(60000);
    data=read_pad();
    assert(!(data.buttons & BTN_TOUCHPAD) && touch_at(&data,1440));
    usleep(220000);
    data=read_pad();
    assert(data.buttons==0 && data.touch_count==0);

    /* L1 + the right click is a left click (photo mode on a pad without a touchpad). The side
     * is chosen when the click starts and kept until it ends. */
    inject(path,"l1 touchpad_right");
    data=read_pad();
    assert((data.buttons & BTN_L1) && touch_at(&data,480));
    inject(path,"touchpad_right");
    data=read_pad();
    assert(!(data.buttons & BTN_L1) && touch_at(&data,480));
    inject(path,"");
    data=read_pad(); /* the release is seen here: the tail starts */
    usleep(220000);
    data=read_pad();
    assert(data.buttons==0 && data.touch_count==0);

    /* The settings menu takes the input and ends a click; the source starts a new one after. */
    inject(path,"touchpad_right");
    usleep(60000);
    data=read_pad();
    assert(touch_at(&data,1440));
    capture=1;
    data=read_pad();
    assert(data.buttons==0 && data.touch_count==0);
    capture=0;
    data=read_pad();
    assert(!(data.buttons & BTN_TOUCHPAD) && touch_at(&data,1440));
    inject(path,"");
    data=read_pad(); /* the release is seen here: the tail starts */
    usleep(220000);
    data=read_pad();
    assert(data.buttons==0 && data.touch_count==0);

    SDL_VirtualJoystickTouchpadDesc touch={.nfingers=2};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;
    desc.axis_mask=(1u<<SDL_GAMEPAD_AXIS_COUNT)-1;
    desc.name="tlg test controller";
    desc.vendor_id=0x1d50;
    desc.product_id=0x6189;
    desc.ntouchpads=1;
    desc.touchpads=&touch;
    desc.Rumble=take_rumble;
    SDL_JoystickID id=SDL_AttachVirtualJoystick(&desc);
    assert(id!=0);
    SDL_Joystick *joystick=SDL_OpenJoystick(id);
    assert(joystick);
    /* A real touchpad: the fingers and the click go to the game as they are. */
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,true,0.75f,0.5f,1.0f));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,true,0.25f,1.0f,1.0f));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,true));
    pump();
    data=read_pad();
    assert(gamepad && data.touch_count==2 && (data.buttons & BTN_TOUCHPAD));
    assert(data.touches[0].x==1439 && data.touches[0].y==471 && data.touches[0].id==0);
    assert(data.touches[1].x==480 && data.touches[1].y==942 && data.touches[1].id==1);
    capture=1;
    data=read_pad();
    assert(data.touch_count==0 && data.buttons==0);
    capture=0;
    /* The click without a finger is played as a left click. */
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,false,0,0,0));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,false,0,0,0));
    pump();
    data=read_pad();
    assert(!(data.buttons & BTN_TOUCHPAD) && touch_at(&data,480));
    usleep(60000);
    data=read_pad();
    assert((data.buttons & BTN_TOUCHPAD) && touch_at(&data,480));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,false));
    pump();
    data=read_pad();
    usleep(220000);
    data=read_pad();
    assert(data.buttons==0 && data.touch_count==0);
    /* Back (Share, View) is the right click: the pause menu. With L1 it is the left click. */
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_BACK,true));
    pump();
    data=read_pad();
    assert(!(data.buttons & BTN_TOUCHPAD) && touch_at(&data,1440));
    usleep(60000);
    data=read_pad();
    assert((data.buttons & BTN_TOUCHPAD) && touch_at(&data,1440));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_BACK,false));
    pump();
    data=read_pad();
    usleep(220000);
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,true));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_BACK,true));
    pump();
    data=read_pad();
    assert((data.buttons & BTN_L1) && !(data.buttons & BTN_TOUCHPAD) && touch_at(&data,480));
    usleep(60000);
    data=read_pad();
    assert((data.buttons & (BTN_L1|BTN_TOUCHPAD))==(BTN_L1|BTN_TOUCHPAD) && touch_at(&data,480));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,false));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_BACK,false));
    pump();
    data=read_pad();
    usleep(220000);
    data=read_pad();
    assert(data.buttons==0 && data.touch_count==0);
    /* Rumble (issue #194): the game's strength arrives; off stops a running one and lets nothing through. */
    static const uint8_t strong[2]={255,128}, weak[2]={10,20};
    assert(pad_vibration(1,strong)==0 && rumble_low==65535 && rumble_high==128*257);
    rumble=0;
    assert(pad_vibration(1,strong)==0 && rumble_low==0 && rumble_high==0);
    assert(pad_vibration(1,weak)==0 && rumble_low==0 && rumble_high==0);
    rumble=1;
    assert(pad_vibration(1,weak)==0 && rumble_low==10*257 && rumble_high==20*257);
    SDL_CloseJoystick(joystick);
    if (gamepad) SDL_CloseGamepad(gamepad);
    gamepad=NULL;
    assert(SDL_DetachVirtualJoystick(id));

    /* Mouse, camera hooks in: motion becomes a turn for the camera (right: yaw down, forward:
     * pitch up), the stick stays centred; with no camera pass for 300 ms motion is dropped. */
    test_mouse.captured=1;
    tlg_mouse_cam_ready=1;
    data=read_pad();
    ++tlg_mouse_cam_passes;
    test_mouse.dx=100; test_mouse.dy=-50;
    data=read_pad();
    assert(data.right_x==128 && data.right_y==128);
    {
        float f[2];
        uint64_t v=__atomic_exchange_n(&tlg_mouse_cam_pending,0,__ATOMIC_ACQ_REL);
        memcpy(f,&v,sizeof f);
        const float k=MOUSE_CAMERA_DEG_PER_COUNT*3.14159265f/180.0f;
        assert(fabsf(f[1]+100*k)<1e-5f && fabsf(f[0]-50*k)<1e-5f);
    }
    usleep(320000);
    test_mouse.dx=100;
    data=read_pad();
    assert(tlg_mouse_cam_pending==0);
    tlg_mouse_cam_ready=0;
    test_mouse.captured=0;
    data=read_pad();

    /* Mouse, no camera hooks: motion turns the right stick and stops with the mouse; buttons and wheel notches
     * press their default PS4 buttons (left Triangle, right R1, middle Square). */
    test_mouse.captured=1;
    data=read_pad(); /* first sample: the time base */
    usleep(20000);
    test_mouse.dx=96; /* ~4800 counts/s over 20 ms: past a full deflection */
    data=read_pad();
    assert(data.right_x>=250 && data.right_y==128);
    usleep(20000);
    data=read_pad(); /* still: back to the centre at once */
    usleep(20000);
    data=read_pad();
    assert(data.right_x==128 && data.right_y==128);
    usleep(20000);
    test_mouse.dy=-12; /* up, slower: a partial deflection past the game's dead zone */
    data=read_pad();
    assert(data.right_y<128-13 && data.right_y>20 && data.right_x==128);
    test_input.invert_y=1;
    usleep(20000);
    test_mouse.dy=-12;
    data=read_pad();
    assert(data.right_y>128+13);
    test_input.invert_y=0;
    test_mouse.held=1u<<2; /* right button held */
    data=read_pad();
    assert(data.buttons & BTN_R1);
    test_mouse.held=0;
    test_mouse.pressed=1u<<0; /* a left click between two samples is still seen once */
    data=read_pad();
    assert((data.buttons & BTN_TRIANGLE) && !(data.buttons & BTN_R1));
    data=read_pad();
    assert(!(data.buttons & BTN_TRIANGLE));
    test_mouse.held=1u<<1;
    data=read_pad();
    assert(data.buttons & BTN_SQUARE);
    test_mouse.held=0;
    /* The Steam Deck's controls in Desktop Mode: Steam's mouse copy of them is not read. */
    deck_echo=1;
    test_mouse.held=1u<<1; test_mouse.dx=96;
    usleep(20000);
    data=read_pad();
    assert(data.buttons==0 && data.right_x==128);
    deck_echo=0;
    test_mouse.held=0; test_mouse.dx=0;
    data=read_pad();
    /* The wheel is free by default; mapped, each notch is one press. */
    key_map.entries[key_map.count++]=(ButtonSource){WHEEL_DOWN,BTN_DOWN};
    test_mouse.wheel_down=2;
    data=read_pad();
    assert(data.buttons & BTN_DOWN);
    usleep(100000);
    data=read_pad();
    assert(!(data.buttons & BTN_DOWN)); /* the gap between the two notches */
    usleep(50000);
    data=read_pad();
    assert(data.buttons & BTN_DOWN);
    usleep(130000);
    data=read_pad();
    assert(!(data.buttons & BTN_DOWN));
    /* Released (Esc, menu, focus lost) or turned off: nothing from the mouse. */
    test_mouse.held=1u<<0; test_mouse.dx=500; test_mouse.captured=0;
    data=read_pad();
    assert(data.right_x==128 && !(data.buttons & BTN_TRIANGLE));
    test_mouse.captured=1; test_input.mouse_enabled=0;
    data=read_pad();
    assert(data.right_x==128 && !(data.buttons & BTN_TRIANGLE));
    test_mouse.held=0;
    test_input.mouse_enabled=1; test_mouse.captured=0;

    /* Issue 351: with the game's stick reader in the image, a pushed stick is handed over past the
     * game's own 25 % radius, so the strength the game computes is the stick as it was here. */
    {
        enum { AT=0x14f1874 };
        const size_t size=AT+64;
        unsigned char *image=calloc(1,size);
        assert(image);
        const float reader[8]={1.f/128.f,1.f,-1.f,-3.f,-0.5f,0.25f,-0.25f,1.f/0.75f};
        memcpy(image+AT,reader,sizeof reader);
        runtime_pad_set_image((uintptr_t)image,size);
        inject(path,"");
        data=read_pad();
        assert(data.left_x==128 && data.left_y==128 && data.right_x==128 && data.right_y==128);
        static const char *const tokens[]={"rx=129","rx=255","lx=0","ly=191","lx=160 ly=96"};
        for (size_t i=0;i<sizeof(tokens)/sizeof(*tokens);++i) {
            inject(path,tokens[i]);
            data=read_pad();
            for (int s=0;s<2;++s) {
                const uint8_t want[2]={(uint8_t)(injected.stick[2*s]<0 ? 128 : injected.stick[2*s]),
                                       (uint8_t)(injected.stick[2*s+1]<0 ? 128 : injected.stick[2*s+1])};
                const uint8_t got[2]={s ? data.right_x : data.left_x,s ? data.right_y : data.left_y};
                float wl=hypotf(stick_axis(want[0]),stick_axis(want[1]));
                if (wl>1.f) wl=1.f;
                /* the game's own reading: (byte-128)/128 per axis, 25 % radius, the rest stretched */
                const float gx=fminf(fmaxf((got[0]-128)/128.f,-1.f),1.f), gy=fminf(fmaxf((got[1]-128)/128.f,-1.f),1.f);
                float gl=fminf(hypotf(gx,gy),1.f);
                gl=gl>=0.25f ? (gl-0.25f)/0.75f : 0.f;
                assert(fabsf(gl-wl)<0.02f);
                assert(wl==0.f || ((got[0]>128)==(want[0]>128) && (got[1]>128)==(want[1]>128)));
            }
        }
        inject(path,"rx=129");
        data=read_pad();
        assert(data.right_x==128+33 && data.right_y==128); /* the smallest push: just past the radius */
        assert(photo_seen[2]==129 && photo_seen[3]==128); /* photo mode reads the player's stick */
        runtime_pad_set_image(0,0);
        free(image);
    }
    SDL_Quit();
    unlink(path);
    puts("PASS: pad ABI, staged left/right clicks, L1 chord, SDL touch coordinates, overlay capture, mouse, game stick radius");
}
