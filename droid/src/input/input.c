/*
 * DroidNew - input: virtual touch controller, physical gamepads, keyboards
 * and gyroscope camera, merged into one N64 controller.
 *
 * Producers (Android UI thread, SDL event loop) push events into a locked
 * queue; the game thread drains it once per frame in input_update().
 */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "droid/platform.h"
#include "droid/runtime.h"

/* ------------------------------------------------------------ event queue */

enum EvType { EV_TOUCH, EV_PAD_BUTTONS, EV_PAD_AXES, EV_PAD_CONNECTED, EV_KEY, EV_GYRO };

struct Event {
    enum EvType type;
    int id;
    int phase;
    float f[6];
    uint32_t u;
};

#define QUEUE_SIZE 512
static struct Event sQueue[QUEUE_SIZE];
static int sQHead, sQTail;
static pthread_mutex_t sQLock = PTHREAD_MUTEX_INITIALIZER;

static void enqueue(const struct Event *ev) {
    pthread_mutex_lock(&sQLock);
    int next = (sQTail + 1) % QUEUE_SIZE;
    if (next != sQHead) {
        sQueue[sQTail] = *ev;
        sQTail = next;
    }
    pthread_mutex_unlock(&sQLock);
}

void input_touch(int pointerId, enum DroidTouchPhase phase, float x, float y) {
    struct Event ev = { EV_TOUCH, pointerId, phase, { x, y } , 0 };
    enqueue(&ev);
}

void input_gamepad_buttons(uint16_t buttons) {
    struct Event ev = { EV_PAD_BUTTONS, 0, 0, { 0 }, buttons };
    enqueue(&ev);
}

void input_gamepad_axes(float lx, float ly, float rx, float ry, float lt, float rt) {
    struct Event ev = { EV_PAD_AXES, 0, 0, { lx, ly, rx, ry, lt, rt }, 0 };
    enqueue(&ev);
}

void input_gamepad_connected(bool connected) {
    struct Event ev = { EV_PAD_CONNECTED, 0, connected, { 0 }, 0 };
    enqueue(&ev);
}

void input_keyboard(int key, bool down) {
    struct Event ev = { EV_KEY, key, down, { 0 }, 0 };
    enqueue(&ev);
}

void input_gyro(float pitchRate, float yawRate) {
    struct Event ev = { EV_GYRO, 0, 0, { pitchRate, yawRate }, 0 };
    enqueue(&ev);
}

/* ---------------------------------------------------------- touch layout */

enum TouchCtl {
    TC_NONE = -1,
    TC_A, TC_B, TC_Z, TC_START, TC_L, TC_R, TC_CUP, TC_CDOWN, TC_CLEFT, TC_CRIGHT, TC_MENU,
    TC_COUNT
};

static const uint16_t kCtlMask[TC_COUNT] = {
    DROID_BTN_A, DROID_BTN_B, DROID_BTN_Z, DROID_BTN_START, DROID_BTN_L, DROID_BTN_R,
    DROID_BTN_CUP, DROID_BTN_CDOWN, DROID_BTN_CLEFT, DROID_BTN_CRIGHT, 0,
};
static const char *const kCtlLabel[TC_COUNT] = {
    "A", "B", "Z", "START", "L", "R", "^", "v", "<", ">", "=",
};
static const uint32_t kCtlColor[TC_COUNT] = {
    0x3070FF00, 0x30C04000, 0x90909000, 0xE0404000, 0xB0B0B000, 0xB0B0B000,
    0xF0C02000, 0xF0C02000, 0xF0C02000, 0xF0C02000, 0x00000000,
};

struct Layout {
    int w, h;
    float unit;
    float cx[TC_COUNT], cy[TC_COUNT], r[TC_COUNT];
    float stickX, stickY, stickR; /* resting position of the virtual stick */
    float stickZoneX1, stickZoneY0;
};
static struct Layout L;

static void compute_layout(void) {
    int w, h, il, it, ir, ib;
    float u, dpi;
    platform_get_drawable_size(&w, &h);
    platform_get_safe_insets(&il, &it, &ir, &ib);
    dpi = platform_dpi();
    if (dpi <= 0.0f) {
        dpi = 160.0f;
    }
    /* about 0.42 inch, but never more than 11% of the short edge */
    u = dpi * 0.42f;
    if (u > h * 0.11f) {
        u = h * 0.11f;
    }
    u *= gDroidSettings.touchScale / 100.0f;
    L.w = w;
    L.h = h;
    L.unit = u;

    {
        float right = (float) (w - ir), bottom = (float) (h - ib), left = (float) il, top = (float) it;
        float ccx = right - 2.9f * u, ccy = bottom - 4.9f * u;
#define SET(c, x, y, rr) (L.cx[c] = (x), L.cy[c] = (y), L.r[c] = (rr) * u)
        SET(TC_A, right - 1.4f * u, bottom - 2.2f * u, 0.80f);
        SET(TC_B, right - 3.2f * u, bottom - 1.3f * u, 0.70f);
        SET(TC_Z, right - 4.9f * u, bottom - 0.9f * u, 0.55f);
        SET(TC_CUP, ccx, ccy - 0.9f * u, 0.42f);
        SET(TC_CDOWN, ccx, ccy + 0.9f * u, 0.42f);
        SET(TC_CLEFT, ccx - 0.9f * u, ccy, 0.42f);
        SET(TC_CRIGHT, ccx + 0.9f * u, ccy, 0.42f);
        SET(TC_R, right - 1.1f * u, top + 0.9f * u, 0.55f);
        SET(TC_L, left + 1.1f * u, top + 0.9f * u, 0.55f);
        SET(TC_START, w * 0.5f, bottom - 0.6f * u, 0.45f);
        SET(TC_MENU, w * 0.5f, top + 0.6f * u, 0.40f);
#undef SET
        L.stickX = left + 2.3f * u;
        L.stickY = bottom - 2.3f * u;
        L.stickR = 1.35f * u;
        L.stickZoneX1 = w * 0.45f;
        L.stickZoneY0 = top + 1.8f * u;
    }
}

/* ------------------------------------------------------------ live state */

#define MAX_POINTERS 10
struct Pointer {
    bool active;
    int id;
    bool isStick;
    int ctl;              /* TC_* under the finger */
    float x0, y0, x, y;   /* down point / current */
};
static struct Pointer sPtr[MAX_POINTERS];

static bool sPadConnected;
static bool sTouchPreferred = true;  /* last input came from the touch screen */
static uint16_t sPadButtons;
static float sPadAxes[6];
static bool sKeys[DROID_KEY_COUNT];
static float sGyroYawAccum;
static int sGyroPulse;        /* >0: C-right frames, <0: C-left frames */

static uint16_t sButtons, sPrevButtons;
static int8_t sStickX, sStickY;
static uint16_t sTouchPrevMask;

static const uint16_t kKeyMask[DROID_KEY_COUNT] = {
    0, 0, 0, 0,
    DROID_BTN_A, DROID_BTN_B, DROID_BTN_Z, DROID_BTN_START, DROID_BTN_L, DROID_BTN_R,
    DROID_BTN_CUP, DROID_BTN_CDOWN, DROID_BTN_CLEFT, DROID_BTN_CRIGHT, 0, 0,
};

void input_init(void) {
    memset(sPtr, 0, sizeof(sPtr));
    compute_layout();
}

static int hit_test(float x, float y) {
    int c, best = TC_NONE;
    float bestD = 1e30f;
    for (c = 0; c < TC_COUNT; c++) {
        float dx = x - L.cx[c], dy = y - L.cy[c];
        float d = dx * dx + dy * dy;
        float rr = L.r[c] * 1.3f;
        if (d < rr * rr && d < bestD) {
            bestD = d;
            best = c;
        }
    }
    return best;
}

static struct Pointer *find_ptr(int id, bool create) {
    int i;
    for (i = 0; i < MAX_POINTERS; i++) {
        if (sPtr[i].active && sPtr[i].id == id) {
            return &sPtr[i];
        }
    }
    if (create) {
        for (i = 0; i < MAX_POINTERS; i++) {
            if (!sPtr[i].active) {
                memset(&sPtr[i], 0, sizeof(sPtr[i]));
                sPtr[i].active = true;
                sPtr[i].id = id;
                sPtr[i].ctl = TC_NONE;
                return &sPtr[i];
            }
        }
    }
    return NULL;
}

static void handle_touch(const struct Event *ev) {
    float x = ev->f[0], y = ev->f[1];
    struct Pointer *p;

    sTouchPreferred = true;
    if (ui_menu_is_open()) {
        ui_menu_touch(ev->id, (enum DroidTouchPhase) ev->phase, x, y);
        /* drop any game-side finger state */
        p = find_ptr(ev->id, false);
        if (p != NULL) {
            p->active = false;
        }
        return;
    }

    switch (ev->phase) {
        case TOUCH_DOWN:
            p = find_ptr(ev->id, true);
            if (p == NULL) {
                return;
            }
            p->x0 = p->x = x;
            p->y0 = p->y = y;
            p->ctl = hit_test(x, y);
            if (p->ctl == TC_MENU) {
                p->active = false;
                ui_menu_open();
                return;
            }
            p->isStick = (p->ctl == TC_NONE && x < L.stickZoneX1 && y > L.stickZoneY0);
            break;
        case TOUCH_MOVE:
            p = find_ptr(ev->id, false);
            if (p == NULL) {
                return;
            }
            p->x = x;
            p->y = y;
            if (!p->isStick) {
                /* allow sliding a thumb across buttons (A -> B, C-buttons) */
                int c = hit_test(x, y);
                if (c != TC_MENU) {
                    p->ctl = c;
                }
            }
            break;
        default:
            p = find_ptr(ev->id, false);
            if (p != NULL) {
                p->active = false;
            }
            break;
    }
}

static void touch_state(uint16_t *mask, float *sx, float *sy) {
    int i;
    *mask = 0;
    *sx = *sy = 0.0f;
    for (i = 0; i < MAX_POINTERS; i++) {
        struct Pointer *p = &sPtr[i];
        if (!p->active) {
            continue;
        }
        if (p->isStick) {
            float dx = (p->x - p->x0) / L.stickR, dy = (p->y - p->y0) / L.stickR;
            float m = sqrtf(dx * dx + dy * dy);
            if (m > 1.0f) {
                /* drag the floating base along so direction changes stay responsive */
                p->x0 = p->x - dx / m * L.stickR;
                p->y0 = p->y - dy / m * L.stickR;
                dx /= m;
                dy /= m;
            }
            *sx = dx;
            *sy = -dy;
        } else if (p->ctl >= 0) {
            *mask |= kCtlMask[p->ctl];
        }
    }
}

static float deadzone(float v, float dz) {
    if (fabsf(v) < dz) {
        return 0.0f;
    }
    return (v - (v > 0 ? dz : -dz)) / (1.0f - dz);
}

void input_update(void) {
    struct Event ev;
    uint16_t buttons = 0, touchMask;
    float sx = 0.0f, sy = 0.0f, tx, ty;
    int i;

    if (L.w == 0) {
        compute_layout();
    } else {
        int w, h;
        platform_get_drawable_size(&w, &h);
        if (w != L.w || h != L.h) {
            compute_layout();
        }
    }

    for (;;) {
        pthread_mutex_lock(&sQLock);
        if (sQHead == sQTail) {
            pthread_mutex_unlock(&sQLock);
            break;
        }
        ev = sQueue[sQHead];
        sQHead = (sQHead + 1) % QUEUE_SIZE;
        pthread_mutex_unlock(&sQLock);

        switch (ev.type) {
            case EV_TOUCH:
                handle_touch(&ev);
                break;
            case EV_PAD_BUTTONS:
                sPadButtons = (uint16_t) ev.u;
                if (ev.u != 0) {
                    sTouchPreferred = false;
                }
                break;
            case EV_PAD_AXES:
                memcpy(sPadAxes, ev.f, sizeof(sPadAxes));
                if (fabsf(ev.f[0]) > 0.3f || fabsf(ev.f[1]) > 0.3f) {
                    sTouchPreferred = false;
                }
                break;
            case EV_PAD_CONNECTED:
                sPadConnected = ev.phase != 0;
                sTouchPreferred = !sPadConnected;
                if (!sPadConnected) {
                    sPadButtons = 0;
                    memset(sPadAxes, 0, sizeof(sPadAxes));
                }
                break;
            case EV_KEY:
                if (ev.id >= 0 && ev.id < DROID_KEY_COUNT) {
                    if (ev.id == DROID_KEY_MENU) {
                        if (ev.phase) {
                            if (ui_menu_is_open()) {
                                ui_menu_close();
                            } else {
                                ui_menu_open();
                            }
                        }
                    } else {
                        sKeys[ev.id] = ev.phase != 0;
                    }
                }
                break;
            case EV_GYRO:
                if (gDroidSettings.gyroCamera) {
                    /* ~1/120 s per sample is typical; integrate yaw in radians */
                    float yaw = ev.f[1] * (gDroidSettings.invertCameraX ? -1.0f : 1.0f);
                    sGyroYawAccum += yaw * (1.0f / 120.0f) * gDroidSettings.gyroSensitivity / 100.0f;
                }
                break;
        }
    }

    /* touch */
    touch_state(&touchMask, &tx, &ty);
    buttons |= touchMask;
    if (tx != 0.0f || ty != 0.0f) {
        sx = tx;
        sy = ty;
    }
    if (gDroidSettings.touchHaptics && (touchMask & ~sTouchPrevMask) != 0) {
        platform_haptic_tick();
    }
    sTouchPrevMask = touchMask;

    /* physical gamepad */
    if (sPadConnected) {
        float lx = sPadAxes[0], ly = sPadAxes[1];
        float m = sqrtf(lx * lx + ly * ly);
        buttons |= sPadButtons;
        if (m > 0.15f) {
            float k = deadzone(m, 0.15f) / m;
            if (k * m > 1.0f) {
                k = 1.0f / m;
            }
            sx = lx * k;
            sy = ly * k;
        }
        {
            float rx = sPadAxes[2] * (gDroidSettings.invertCameraX ? -1.0f : 1.0f);
            if (rx > 0.5f) buttons |= DROID_BTN_CRIGHT;
            if (rx < -0.5f) buttons |= DROID_BTN_CLEFT;
            if (sPadAxes[3] > 0.5f) buttons |= DROID_BTN_CUP;
            if (sPadAxes[3] < -0.5f) buttons |= DROID_BTN_CDOWN;
            if (sPadAxes[4] > 0.5f) buttons |= DROID_BTN_Z;
            if (sPadAxes[5] > 0.5f) buttons |= DROID_BTN_R;
        }
    }

    /* keyboard */
    {
        float kx = (sKeys[DROID_KEY_RIGHT] ? 1.0f : 0.0f) - (sKeys[DROID_KEY_LEFT] ? 1.0f : 0.0f);
        float ky = (sKeys[DROID_KEY_UP] ? 1.0f : 0.0f) - (sKeys[DROID_KEY_DOWN] ? 1.0f : 0.0f);
        if (kx != 0.0f || ky != 0.0f) {
            float m = sqrtf(kx * kx + ky * ky);
            float s = sKeys[DROID_KEY_WALK] ? 0.45f : 1.0f;
            sx = kx / m * s;
            sy = ky / m * s;
        }
        for (i = 0; i < DROID_KEY_COUNT; i++) {
            if (sKeys[i]) {
                buttons |= kKeyMask[i];
            }
        }
    }

    /* gyro: each ~25 degrees of turn nudges Lakitu with a C-button tap */
    if (gDroidSettings.gyroCamera) {
        const float step = 0.44f;
        if (sGyroPulse > 0) {
            buttons |= DROID_BTN_CLEFT;
            sGyroPulse--;
        } else if (sGyroPulse < 0) {
            buttons |= DROID_BTN_CRIGHT;
            sGyroPulse++;
        } else if (sGyroYawAccum > step) {
            sGyroYawAccum -= step;
            sGyroPulse = 2;
        } else if (sGyroYawAccum < -step) {
            sGyroYawAccum += step;
            sGyroPulse = -2;
        }
        /* bleed off slow drift */
        sGyroYawAccum *= 0.985f;
    } else {
        sGyroYawAccum = 0.0f;
        sGyroPulse = 0;
    }

    if (ui_menu_is_open()) {
        /* menu navigation with pads / keyboards; the game sees nothing */
        uint16_t pressed = buttons & ~sPrevButtons;
        sPrevButtons = buttons;
        ui_menu_input(pressed, (int8_t) (sx * 80.0f), (int8_t) (sy * 80.0f));
        sButtons = 0;
        sStickX = sStickY = 0;
        return;
    }
    sPrevButtons = buttons;
    sButtons = buttons;
    sStickX = (int8_t) lrintf(sx * 80.0f);
    sStickY = (int8_t) lrintf(sy * 80.0f);
}

void input_get_n64(uint16_t *buttons, int8_t *stickX, int8_t *stickY) {
    *buttons = sButtons;
    *stickX = sStickX;
    *stickY = sStickY;
}

bool input_touch_controls_visible(void) {
    if (gDroidSettings.touchOpacity <= 0) {
        return false;
    }
    if (sPadConnected && gDroidSettings.hideTouchWithPad && !sTouchPreferred) {
        return false;
    }
    return true;
}

/* -------------------------------------------------------------- drawing */

static uint32_t with_alpha(uint32_t rgb, float a) {
    int ai = (int) (a * 255.0f);
    if (ai < 0) ai = 0;
    if (ai > 255) ai = 255;
    return (rgb & 0xFFFFFF00) | (uint32_t) ai;
}

void input_draw_overlay(void) {
    float op;
    int c, i;
    bool stickActive = false;
    float sbx = L.stickX, sby = L.stickY, knx = L.stickX, kny = L.stickY;

    if (L.w == 0) {
        compute_layout();
    }
    if (!input_touch_controls_visible() || ui_menu_is_open()) {
        /* still offer a way into the settings menu */
        if (!ui_menu_is_open() && !(sPadConnected && !sTouchPreferred)) {
            gfx_overlay_circle(L.cx[TC_MENU], L.cy[TC_MENU], L.r[TC_MENU], 0, 0x00000050);
            gfx_overlay_text(L.cx[TC_MENU] - gfx_overlay_text_width(L.unit / 22.0f, "=") / 2,
                             L.cy[TC_MENU] - L.unit / 6.0f, L.unit / 22.0f, 0xFFFFFF90, "=");
        }
        return;
    }
    op = gDroidSettings.touchOpacity / 100.0f;

    for (i = 0; i < MAX_POINTERS; i++) {
        if (sPtr[i].active && sPtr[i].isStick) {
            float dx = sPtr[i].x - sPtr[i].x0, dy = sPtr[i].y - sPtr[i].y0;
            float m = sqrtf(dx * dx + dy * dy);
            stickActive = true;
            sbx = sPtr[i].x0;
            sby = sPtr[i].y0;
            if (m > L.stickR) {
                dx = dx / m * L.stickR;
                dy = dy / m * L.stickR;
            }
            knx = sbx + dx;
            kny = sby + dy;
        }
    }
    gfx_overlay_circle(sbx, sby, L.stickR, 0, with_alpha(0x00000000, 0.25f * op));
    gfx_overlay_circle(sbx, sby, L.stickR, L.unit * 0.06f, with_alpha(0xFFFFFF00, 0.55f * op));
    gfx_overlay_circle(knx, kny, L.unit * 0.55f, 0, with_alpha(0xFFFFFF00, (stickActive ? 0.75f : 0.5f) * op));

    for (c = 0; c < TC_COUNT; c++) {
        bool down = (c != TC_MENU) && (sTouchPrevMask & kCtlMask[c]) != 0;
        float a = (down ? 0.85f : 0.5f) * op;
        float r = L.r[c];
        float ts = r / 14.0f;
        const char *lab = kCtlLabel[c];
        if (c == TC_START || c == TC_L || c == TC_R) {
            ts = r / 22.0f;
        }
        gfx_overlay_circle(L.cx[c], L.cy[c], r, 0, with_alpha(kCtlColor[c], a));
        gfx_overlay_circle(L.cx[c], L.cy[c], r, L.unit * 0.04f, with_alpha(0xFFFFFF00, a));
        gfx_overlay_text(L.cx[c] - gfx_overlay_text_width(ts, lab) / 2.0f, L.cy[c] - 3.5f * ts, ts,
                         with_alpha(0xFFFFFF00, fminf(1.0f, a + 0.3f)), lab);
    }
}
