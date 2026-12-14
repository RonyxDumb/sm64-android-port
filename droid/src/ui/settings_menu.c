/*
 * DroidNew - in-game Android settings menu.
 *
 * Drawn with the 2D overlay on top of the frozen game image. Works with
 * touch (tap tabs/rows, tap the left/right half of a value to change it),
 * gamepads and keyboards (D-pad/stick to move, A to change, B/START to close).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "droid/platform.h"
#include "droid/runtime.h"

enum ItemKind { IT_TOGGLE, IT_CHOICE, IT_RANGE, IT_ACTION };

struct Item {
    enum ItemKind kind;
    const char *label;
    const char *help;
    bool *flag;
    int *value;
    int min, max, step;
    const char *suffix;
    const int *choiceValues;
    const char *const *choiceLabels;
    int numChoices;
    void (*action)(void);
};

static void act_test_rumble(void);
static void act_reset_game(void);
static void act_defaults(void);
static void act_close(void);

static const int kAspectVals[] = { ASPECT_STRETCH_WIDE, ASPECT_4_3 };
static const char *const kAspectLabels[] = { "Widescreen", "Original 4:3" };
static const int kMsaaVals[] = { 0, 2, 4 };
static const char *const kMsaaLabels[] = { "Off", "2x", "4x" };
static const int kFilterVals[] = { 0, 1, 2 };
static const char *const kFilterLabels[] = { "N64 3-point", "Bilinear", "Sharp (nearest)" };

#define TOGGLE(l, f, h) { IT_TOGGLE, l, h, &gDroidSettings.f, NULL, 0, 0, 0, NULL, NULL, NULL, 0, NULL }
#define RANGE(l, f, mn, mx, st, sfx, h) { IT_RANGE, l, h, NULL, &gDroidSettings.f, mn, mx, st, sfx, NULL, NULL, 0, NULL }
#define CHOICE(l, f, vals, labs, h) \
    { IT_CHOICE, l, h, NULL, &gDroidSettings.f, 0, 0, 0, NULL, vals, labs, (int) (sizeof(vals) / sizeof(vals[0])), NULL }
#define ACTION(l, fn, h) { IT_ACTION, l, h, NULL, NULL, 0, 0, 0, NULL, NULL, NULL, 0, fn }

static struct Item sVideo[] = {
    CHOICE("Aspect ratio", aspect, kAspectVals, kAspectLabels, "Widescreen renders the 3D world to the full display"),
    RANGE("Resolution", renderScale, 50, 100, 10, "%", "Internal resolution relative to the display"),
    CHOICE("Anti-aliasing", msaa, kMsaaVals, kMsaaLabels, "Multisample anti-aliasing"),
    CHOICE("Texture filter", textureFilter, kFilterVals, kFilterLabels, "3-point reproduces the N64 look"),
    TOGGLE("Performance overlay", showFps, "Frame rate and renderer statistics"),
};
static struct Item sControls[] = {
    RANGE("Touch opacity", touchOpacity, 0, 100, 10, "%", "0% hides the virtual controller"),
    RANGE("Touch size", touchScale, 50, 150, 10, "%", "Scale of the on-screen buttons"),
    TOGGLE("Touch haptics", touchHaptics, "Short vibration when a virtual button is pressed"),
    TOGGLE("Hide touch with gamepad", hideTouchWithPad, "Hide the virtual controller while a pad is used"),
    TOGGLE("Gyro camera", gyroCamera, "Turn the phone to rotate the camera"),
    RANGE("Gyro sensitivity", gyroSensitivity, 10, 300, 10, "%", NULL),
    TOGGLE("Invert camera X", invertCameraX, "Applies to gyro and right stick"),
};
static struct Item sFeel[] = {
    TOGGLE("Rumble Pak", rumble, "Shindou Rumble Pak effects through the vibrator"),
    RANGE("Rumble strength", rumbleStrength, 10, 100, 10, "%", NULL),
    ACTION("Test rumble", act_test_rumble, NULL),
    RANGE("Volume", masterVolume, 0, 100, 10, "%", NULL),
};
static struct Item sSystem[] = {
    TOGGLE("Battery saver", batterySaver, "Lower resolution when Android requests power saving"),
    ACTION("Reset game", act_reset_game, "Like pressing RESET on the console"),
    ACTION("Restore defaults", act_defaults, NULL),
    ACTION("Resume", act_close, NULL),
};

struct Tab {
    const char *name;
    struct Item *items;
    int count;
};
static struct Tab sTabs[] = {
    { "Video", sVideo, (int) (sizeof(sVideo) / sizeof(sVideo[0])) },
    { "Controls", sControls, (int) (sizeof(sControls) / sizeof(sControls[0])) },
    { "Rumble & Audio", sFeel, (int) (sizeof(sFeel) / sizeof(sFeel[0])) },
    { "System", sSystem, (int) (sizeof(sSystem) / sizeof(sSystem[0])) },
};
#define NUM_TABS ((int) (sizeof(sTabs) / sizeof(sTabs[0])))

static bool sOpen;
static int sTab;
static int sSel;           /* -1 = tab bar */
static uint64_t sRumbleTestEnd;
static int sNavRepeat;
static int sLastNavDir;

/* geometry, recomputed per draw */
static float gx, gy, gw, gh, rowH, tabH, scaleText;

bool ui_menu_is_open(void) {
    return sOpen;
}

void ui_menu_open(void) {
    if (!sOpen) {
        sOpen = true;
        sSel = 0;
        sNavRepeat = 0;
    }
}

void ui_menu_close(void) {
    if (sOpen) {
        sOpen = false;
        platform_rumble(0.0f);
        settings_save();
    }
}

static void act_test_rumble(void) {
    if (gDroidSettings.rumble) {
        platform_rumble(gDroidSettings.rumbleStrength / 100.0f);
        sRumbleTestEnd = platform_time_us() + 500000;
    }
}

static void act_reset_game(void) {
    ui_menu_close();
    droid_request_reset();
}

static void act_defaults(void) {
    settings_reset_defaults();
}

static void act_close(void) {
    ui_menu_close();
}

static void change(struct Item *it, int dir) {
    switch (it->kind) {
        case IT_TOGGLE:
            *it->flag = !*it->flag;
            break;
        case IT_RANGE: {
            int v = *it->value + dir * it->step;
            if (v < it->min) v = it->min;
            if (v > it->max) v = it->max;
            *it->value = v;
            break;
        }
        case IT_CHOICE: {
            int i, cur = 0;
            for (i = 0; i < it->numChoices; i++) {
                if (it->choiceValues[i] == *it->value) {
                    cur = i;
                }
            }
            cur = (cur + dir + it->numChoices) % it->numChoices;
            *it->value = it->choiceValues[cur];
            break;
        }
        case IT_ACTION:
            it->action();
            break;
    }
}

static void value_text(const struct Item *it, char *buf, size_t n) {
    int i;
    switch (it->kind) {
        case IT_TOGGLE:
            snprintf(buf, n, "%s", *it->flag ? "On" : "Off");
            break;
        case IT_RANGE:
            snprintf(buf, n, "%d%s", *it->value, it->suffix ? it->suffix : "");
            break;
        case IT_CHOICE:
            snprintf(buf, n, "?");
            for (i = 0; i < it->numChoices; i++) {
                if (it->choiceValues[i] == *it->value) {
                    snprintf(buf, n, "%s", it->choiceLabels[i]);
                }
            }
            break;
        default:
            buf[0] = '\0';
            break;
    }
}

static void layout(void) {
    int w, h, il, it, ir, ib;
    float dpi = platform_dpi();
    platform_get_drawable_size(&w, &h);
    platform_get_safe_insets(&il, &it, &ir, &ib);
    if (dpi <= 0) dpi = 160;
    gw = fminf((float) (w - il - ir) * 0.92f, dpi * 6.5f);
    gh = (float) (h - it - ib) * 0.9f;
    gx = il + ((w - il - ir) - gw) / 2.0f;
    gy = it + ((h - it - ib) - gh) / 2.0f;
    tabH = fminf(gh * 0.12f, dpi * 0.4f);
    rowH = fminf((gh - tabH * 2.2f) / 7.2f, dpi * 0.42f);
    scaleText = rowH / 20.0f;
}

static float row_y(int i) {
    return gy + tabH * 1.6f + i * rowH;
}

bool ui_menu_touch(int pointerId, enum DroidTouchPhase phase, float x, float y) {
    int i;
    struct Tab *t;
    (void) pointerId;
    if (!sOpen) {
        return false;
    }
    if (phase != TOUCH_DOWN) {
        return true;
    }
    layout();
    t = &sTabs[sTab];
    if (x < gx || x > gx + gw || y < gy || y > gy + gh) {
        ui_menu_close();  /* tap outside the panel resumes */
        return true;
    }
    if (y < gy + tabH * 1.2f) {
        int tab = (int) ((x - gx) / (gw / NUM_TABS));
        if (tab >= 0 && tab < NUM_TABS) {
            sTab = tab;
            sSel = 0;
            platform_haptic_tick();
        }
        return true;
    }
    for (i = 0; i < t->count; i++) {
        float ry = row_y(i);
        if (y >= ry && y < ry + rowH) {
            struct Item *it = &t->items[i];
            sSel = i;
            if (it->kind == IT_RANGE || it->kind == IT_CHOICE) {
                change(it, x < gx + gw * 0.75f ? -1 : 1);
            } else {
                change(it, 1);
            }
            platform_haptic_tick();
            return true;
        }
    }
    return true;
}

void ui_menu_input(uint16_t pressed, int8_t stickX, int8_t stickY) {
    struct Tab *t = &sTabs[sTab];
    int dir = 0;

    if (!sOpen) {
        return;
    }
    /* analog stick navigation with auto-repeat */
    if (stickY > 50) dir = 1;
    else if (stickY < -50) dir = 2;
    else if (stickX > 50) dir = 3;
    else if (stickX < -50) dir = 4;
    if (dir != 0) {
        if (dir != sLastNavDir || ++sNavRepeat > 8) {
            if (dir != sLastNavDir) {
                sNavRepeat = 0;
            } else {
                sNavRepeat = 6;
            }
            pressed |= dir == 1 ? DROID_BTN_DUP : dir == 2 ? DROID_BTN_DDOWN : dir == 3 ? DROID_BTN_DRIGHT : DROID_BTN_DLEFT;
        }
    }
    sLastNavDir = dir;

    if (pressed & (DROID_BTN_B | DROID_BTN_START)) {
        ui_menu_close();
        return;
    }
    if (pressed & (DROID_BTN_L | DROID_BTN_Z)) {
        sTab = (sTab + NUM_TABS - 1) % NUM_TABS;
        sSel = 0;
    }
    if (pressed & DROID_BTN_R) {
        sTab = (sTab + 1) % NUM_TABS;
        sSel = 0;
    }
    t = &sTabs[sTab];
    if (pressed & DROID_BTN_DUP) {
        sSel = (sSel + t->count - 1) % t->count;
    }
    if (pressed & DROID_BTN_DDOWN) {
        sSel = (sSel + 1) % t->count;
    }
    if (sSel >= t->count) {
        sSel = t->count - 1;
    }
    if (pressed & DROID_BTN_DLEFT) {
        if (t->items[sSel].kind != IT_ACTION) change(&t->items[sSel], -1);
    }
    if (pressed & DROID_BTN_DRIGHT) {
        if (t->items[sSel].kind != IT_ACTION) change(&t->items[sSel], 1);
    }
    if (pressed & DROID_BTN_A) {
        change(&t->items[sSel], 1);
    }
}

void ui_menu_draw(void) {
    struct Tab *t;
    int i, w, h;
    char buf[96];
    float pad, tw;

    if (!sOpen) {
        return;
    }
    if (sRumbleTestEnd != 0 && platform_time_us() > sRumbleTestEnd) {
        platform_rumble(0.0f);
        sRumbleTestEnd = 0;
    }
    layout();
    platform_get_drawable_size(&w, &h);
    t = &sTabs[sTab];
    pad = rowH * 0.3f;

    gfx_overlay_rect(0, 0, (float) w, (float) h, 0x00000080);
    gfx_overlay_rect(gx, gy, gw, gh, 0x141A28E8);

    /* tabs */
    for (i = 0; i < NUM_TABS; i++) {
        float tx = gx + i * (gw / NUM_TABS);
        float s = scaleText * 0.95f;
        float fit = (gw / NUM_TABS - 12.0f) / gfx_overlay_text_width(1.0f, sTabs[i].name);
        bool sel = (i == sTab);
        if (s > fit) {
            s = fit;
        }
        gfx_overlay_rect(tx + 2, gy + 2, gw / NUM_TABS - 4, tabH * 1.2f - 4, sel ? 0x2D6CDFFF : 0x232B3DFF);
        tw = gfx_overlay_text_width(s, sTabs[i].name);
        gfx_overlay_text(tx + (gw / NUM_TABS - tw) / 2, gy + tabH * 0.6f - 4 * s, s, sel ? 0xFFFFFFFF : 0xA8B0C0FF,
                         sTabs[i].name);
    }

    /* rows */
    for (i = 0; i < t->count; i++) {
        struct Item *it = &t->items[i];
        float ry = row_y(i);
        float s = scaleText;
        bool sel = (i == sSel);
        if (sel) {
            gfx_overlay_rect(gx + pad * 0.5f, ry + 2, gw - pad, rowH - 4, 0x2A3650FF);
        }
        gfx_overlay_text(gx + pad, ry + rowH * 0.5f - 4.5f * s, s, 0xFFFFFFFF, it->label);
        if (it->kind == IT_ACTION) {
            gfx_overlay_text(gx + gw - pad - gfx_overlay_text_width(s, ">"), ry + rowH * 0.5f - 4.5f * s, s,
                             0x7FB2FFFF, ">");
            continue;
        }
        value_text(it, buf, sizeof(buf));
        if (it->kind == IT_TOGGLE) {
            float sw = rowH * 1.3f, sh = rowH * 0.5f;
            float sx = gx + gw - pad - sw, sy = ry + (rowH - sh) / 2;
            bool on = *it->flag;
            gfx_overlay_rect(sx, sy, sw, sh, on ? 0x2D6CDFFF : 0x4A5060FF);
            gfx_overlay_rect(on ? sx + sw - sh : sx, sy, sh, sh, 0xF0F0F0FF);
        } else {
            char full[128];
            snprintf(full, sizeof(full), "<  %s  >", buf);
            tw = gfx_overlay_text_width(s, full);
            gfx_overlay_text(gx + gw - pad - tw, ry + rowH * 0.5f - 4.5f * s, s, 0x7FB2FFFF, full);
        }
    }

    /* footer: help for the selected row + status */
    {
        float s = scaleText * 0.7f;
        float fy = gy + gh - rowH * 0.9f;
        const char *help = (sSel >= 0 && sSel < t->count) ? t->items[sSel].help : NULL;
        if (help != NULL) {
            gfx_overlay_text(gx + pad, fy, s, 0xA8B0C0FF, help);
        }
        if (t->items == sSystem) {
            /* status lines, handy for bug reports (screenshot this tab) */
            int d;
            for (d = 0; d < DIAG_COUNT; d++) {
                gfx_overlay_text(gx + pad, fy - rowH * (DIAG_COUNT - d) * 0.42f, s, 0x8CC8A0FF, droid_diag_get(d));
            }
        }
        snprintf(buf, sizeof(buf), "DroidNew  |  %.0f fps  |  B / Back / tap outside to resume", droid_measured_fps());
        gfx_overlay_text(gx + pad, fy + rowH * 0.45f, s, 0x6A7388FF, buf);
    }
}
