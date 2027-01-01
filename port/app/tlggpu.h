/* C interface of the GPU library (gpu/): the renderer's entries,
 * graphics driver, VideoOut and kernel event queues, adapted to the native loader. */
#ifndef TLGGPU_H
#define TLGGPU_H
#include <stdint.h>
#include "platform/window/window_mouse.h" /* tlggpu_mouse_take, tlggpu_deck_echo */
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* pipeline cache/logs directory */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
} TlgGpuConfig;
/* Registers kernel event queues (needed with or without graphics). */
void tlggpu_register_kernel(void);
/* Creates window, Vulkan device, presenter and GPU command processor. */
int tlggpu_init(const TlgGpuConfig *config);
/* 1 after the player asked to quit (Ctrl+X, window close, controller combo; tlg_lua.cpp TlgQuit): the
 * game's own exit then ends in sceSystemServiceLoadExec, which closes instead of restarting. */
int tlggpu_quit_requested(void);
/* Function for an imported NID ("NID#lib#mod"), or 0 when the GPU library does not provide it. */
uintptr_t tlggpu_resolve(const char *scoped_nid);
/* Called first by the loader's SIGSEGV handler: 1 when a GPU page-tracking fault was handled. */
int tlggpu_handle_fault(void *ucontext, void *address);
/* Trophies (issue #60): the game's trophy file and npbind.dat (copied), the unlock file to keep,
 * and the game language (trophy text language). Unlock returns 1 for a new unlock (pop-up shown);
 * platinum (may be NULL) gets the platinum id when this unlock completed the set, else -1. */
void tlggpu_trophy_setup(const void *trp, uint64_t trp_size, const void *npbind, uint64_t npbind_size,
                         const char *store, int language);
int tlggpu_trophy_unlock(int id, int *platinum);
void tlggpu_trophy_flags(uint32_t flags[4]);
int tlggpu_trophy_next_locked(void);
int tlggpu_trophy_count(void);
/* 1 while the in-game settings menu is open: the game's pad input is held neutral. */
int tlggpu_overlay_captures_input(void);
/* The buttons the game reads now (PS4 pad bits: controller, keyboard and mouse after the
 * remaps), after every pad read. Photo mode takes its buttons from here. */
void tlggpu_pad_kind(int xbox);
/* Button icons (issue #136): 1 = the keyboard or mouse was used last, 0 = a controller. */
void tlggpu_input_device(int kbm);
/* The key and pad remaps for the hint pictures: keys "Hint	source	..
", pad "Hint	Place
". */
void tlggpu_button_maps(const char *keys, const char *pad);
void tlggpu_pad_game_buttons(uint32_t buttons);
/* Photo mode: the sticks as the game would get them (0..255). 1 = the photo camera takes the
 * pad (world running, sticks on the camera): the game gets centered sticks and no buttons. */
int tlggpu_photo_takes_pad(uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);
/* A short message at the top of the screen (any thread). */
void tlggpu_overlay_notice(const char *text, float seconds);
/* Mouse and keyboard settings (tlg.ini; the menu changes the mouse ones live). key_map: the
 * tlg.ini key_map value, the TLG_KEY_MAP syntax (runtime_pad.c), read once at start. */
typedef struct {
    int32_t mouse_enabled, invert_y;
    float sensitivity;
    char key_map[1024];
} TlgGpuInputSettings;
void tlggpu_input_settings(TlgGpuInputSettings *settings);
/* Sound output (tlg.ini audio_device, audio_surround), read when an audio port opens. device: the
 * playback device name, empty = the system default. surround: always open 7.1, also when the device
 * reports stereo (Windows Sonic / Dolby Atmos for Headphones turn it into headphone surround). */
typedef struct {
    int32_t surround;
    char device[256];
} TlgGpuAudioSettings;
void tlggpu_audio_settings(TlgGpuAudioSettings *settings);
/* Mute game sound (tlg.ini audio_mute; the menu changes it live), read for every audio buffer. */
int tlggpu_audio_muted(void);
/* Controller rumble (tlg.ini rumble; the menu changes it live), read for every vibration the game asks for. */
int tlggpu_rumble(void);
/* Camera auto-center (tlg.ini camera_auto_center; the menu changes it live): the setting's own byte,
 * 0 = off, read by the game's camera code every frame (src/camera_hold.h). */
const volatile void *tlggpu_camera_auto_center(void);
/* Freeze report (src/runtime_freeze.c): the GPU library marks its blocking calls (event queue,
 * GPU idle and vblank waits, GPU thread commands, readbacks, page faults) through these hooks. */
typedef void (*TlgGpuWaitBegin)(const char *kind, const void *object, const char *name, uintptr_t frame);
typedef void (*TlgGpuWaitEnd)(void);
void tlggpu_set_wait_hooks(TlgGpuWaitBegin begin, TlgGpuWaitEnd end);
/* The game's kernel semaphores (src/runtime_sema.c): the GPU library signals one as the game's own signal call does
 * (VKB: a backend wait that holds a game worker keeps the game's job scheduler awake, issue 78). */
/* K4 hand-off test (native_test_delay.cpp, /test_delay?sema_spin=us): the semaphores' meters (TSC cycles) and their spin-before-sleep setting */
void tlggpu_set_sema_test(void (*meters)(uint64_t *out, int n), volatile uint64_t *spin_cycles);
/* The game executable's address range, so diagnostics print guest offsets. */
void tlggpu_set_guest_image(uintptr_t base, uint64_t size);
/* Called when tlggpu_install_hooks (arico/binding/game_start.h) says this is not a game the engine knows: tells the player and
 * ends the program, it does not return. */
void tlggpu_engine_cannot_run(void);
/* Flip requests from the game, flips handed to the presenter, presents done, vblank ticks,
 * page-protection faults being handled now and handled so far. */
typedef struct { uint64_t submitted, shown, presented, vblanks, faults_in_progress, faults_handled, loads_waiting; } TlgGpuFrameCounters;
void tlggpu_frame_counters(TlgGpuFrameCounters *out);
/* Number of symbols registered by the vendored libraries (diagnostics). */
unsigned tlggpu_symbol_count(void);
#ifdef __cplusplus
}
#endif
#endif
