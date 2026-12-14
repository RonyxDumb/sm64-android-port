#ifndef DROID_RUNTIME_H
#define DROID_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

struct OSContPad_dummy;

/* ---- core ---------------------------------------------------------------- */
/* Load ROM, install assets, then run the game forever (called on the game thread). */
int droid_main(void);
/* Advance one emulated vertical retrace (60 Hz). */
void droid_vi_retrace(void);
/* Request a soft reset (like pressing the N64 reset button). */
void droid_request_reset(void);

/* ---- ROM / assets -------------------------------------------------------- */
enum DroidRomStatus {
    ROM_OK = 0,
    ROM_MISSING,
    ROM_UNREADABLE,
    ROM_WRONG_VERSION,
};
enum DroidRomStatus droid_rom_load(const char *path);
const char *droid_rom_status_string(enum DroidRomStatus st);
bool droid_assets_install(void);
/* Decompress a MIO0 block. Returns malloc'd buffer (caller frees) or NULL. */
uint8_t *droid_mio0_decode(const uint8_t *src, uint32_t srcLen, uint32_t *outLen);
/* SHA-1 helper */
void droid_sha1(const uint8_t *data, uint32_t len, uint8_t out[20]);

/* ---- graphics ------------------------------------------------------------ */
void gfx_init(void);
void gfx_run(void *displayList);
void gfx_frame_done(void);
/* 2D overlay drawing (screen space, pixels, origin top-left), flushed by gfx_overlay_flush. */
void gfx_overlay_rect(float x, float y, float w, float h, uint32_t rgba);
void gfx_overlay_circle(float cx, float cy, float r, float thickness, uint32_t rgba);
void gfx_overlay_text(float x, float y, float scale, uint32_t rgba, const char *text);
float gfx_overlay_text_width(float scale, const char *text);
void gfx_overlay_flush(void);
/* Statistics for the performance HUD. */
struct GfxStats {
    int drawCalls;
    int triangles;
    int textureUploads;
    int texturesCached;
};
const struct GfxStats *gfx_stats(void);

/* ---- audio --------------------------------------------------------------- */
void aud_init(void);
void aud_run_task(void *cmdList, uint32_t sizeBytes);
void aud_ai_submit(const int16_t *buf, uint32_t bytes);
int aud_ai_remaining_bytes(void);

/* ---- input --------------------------------------------------------------- */
#define DROID_BTN_A       0x8000
#define DROID_BTN_B       0x4000
#define DROID_BTN_Z       0x2000
#define DROID_BTN_START   0x1000
#define DROID_BTN_DUP     0x0800
#define DROID_BTN_DDOWN   0x0400
#define DROID_BTN_DLEFT   0x0200
#define DROID_BTN_DRIGHT  0x0100
#define DROID_BTN_L       0x0020
#define DROID_BTN_R       0x0010
#define DROID_BTN_CUP     0x0008
#define DROID_BTN_CDOWN   0x0004
#define DROID_BTN_CLEFT   0x0002
#define DROID_BTN_CRIGHT  0x0001

enum DroidTouchPhase { TOUCH_DOWN, TOUCH_MOVE, TOUCH_UP, TOUCH_CANCEL };

void input_init(void);
/* Thread-safe event feeds (may be called from the UI thread). */
void input_touch(int pointerId, enum DroidTouchPhase phase, float x, float y);
void input_gamepad_buttons(uint16_t buttons);       /* N64 button mask from a physical pad */
void input_gamepad_axes(float lx, float ly, float rx, float ry, float lt, float rt);
void input_gamepad_connected(bool connected);
/* Logical keys for keyboards / TV remotes / the Android back button. */
enum DroidKey {
    DROID_KEY_UP, DROID_KEY_DOWN, DROID_KEY_LEFT, DROID_KEY_RIGHT, /* analog stick */
    DROID_KEY_A, DROID_KEY_B, DROID_KEY_Z, DROID_KEY_START, DROID_KEY_L, DROID_KEY_R,
    DROID_KEY_CUP, DROID_KEY_CDOWN, DROID_KEY_CLEFT, DROID_KEY_CRIGHT,
    DROID_KEY_WALK,      /* half-tilt modifier */
    DROID_KEY_MENU,      /* toggles the DroidNew settings menu */
    DROID_KEY_COUNT
};
void input_keyboard(int key, bool down);            /* enum DroidKey */
void input_gyro(float pitchDelta, float yawDelta);  /* radians turned since the last sample */
/* Game-thread side */
void input_update(void);
void input_get_n64(uint16_t *buttons, int8_t *stickX, int8_t *stickY);
bool input_touch_controls_visible(void);
void input_draw_overlay(void);

/* ---- haptics ------------------------------------------------------------- */
void rumble_motor(bool on);
void rumble_vi_update(void);
void rumble_stop_all(void);

/* ---- settings ------------------------------------------------------------ */
enum DroidAspect { ASPECT_STRETCH_WIDE = 0, ASPECT_4_3 = 1 };

struct DroidSettings {
    int version;
    /* video */
    int aspect;          /* DroidAspect */
    int renderScale;     /* percent 50..100 of native resolution */
    int msaa;            /* 0, 2, 4 */
    int textureFilter;   /* 0 = N64 3-point, 1 = bilinear, 2 = nearest */
    bool showFps;
    /* controls */
    int touchOpacity;    /* 0..100 */
    int touchScale;      /* 50..150 percent */
    bool touchHaptics;
    bool gyroCamera;
    int gyroSensitivity; /* 10..300 percent */
    bool invertCameraX;
    bool hideTouchWithPad;
    /* rumble */
    bool rumble;
    int rumbleStrength;  /* 0..100 */
    /* audio */
    int masterVolume;    /* 0..100 */
    /* system */
    bool batterySaver;   /* cap to 30 fps & lower res when OS asks */
};

extern struct DroidSettings gDroidSettings;
void settings_load(void);
void settings_save(void);
void settings_reset_defaults(void);

/* ---- in-game Android settings menu --------------------------------------- */
bool ui_menu_is_open(void);
void ui_menu_open(void);
void ui_menu_close(void);
/* Returns true when the menu consumed this touch. */
bool ui_menu_touch(int pointerId, enum DroidTouchPhase phase, float x, float y);
void ui_menu_input(uint16_t pressedButtons, int8_t stickX, int8_t stickY);
void ui_menu_draw(void);

/* ---- diagnostics (shown on the settings menu's System tab) --------------- */
enum DroidDiagSlot { DIAG_ASSETS, DIAG_AUDIO, DIAG_GFX, DIAG_COUNT };
void droid_diag(int slot, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
const char *droid_diag_get(int slot);

/* ---- misc ---------------------------------------------------------------- */
uint64_t droid_frame_counter(void);
float droid_measured_fps(void);

#endif
