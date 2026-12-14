/*
 * DroidNew - persistent settings (simple key=value file in the app's data dir).
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "droid/platform.h"
#include "droid/runtime.h"

struct DroidSettings gDroidSettings;

#define SETTINGS_VERSION 1

enum Kind { K_INT, K_BOOL };

struct Field {
    const char *key;
    enum Kind kind;
    size_t offset;
    int min, max;
};

#define F_INT(name, lo, hi) { #name, K_INT, offsetof(struct DroidSettings, name), lo, hi }
#define F_BOOL(name) { #name, K_BOOL, offsetof(struct DroidSettings, name), 0, 1 }

static const struct Field kFields[] = {
    F_INT(aspect, 0, 1),
    F_INT(renderScale, 50, 100),
    F_INT(msaa, 0, 4),
    F_INT(textureFilter, 0, 2),
    F_BOOL(showFps),
    F_INT(touchOpacity, 0, 100),
    F_INT(touchScale, 50, 150),
    F_BOOL(touchHaptics),
    F_BOOL(gyroCamera),
    F_INT(gyroSensitivity, 10, 300),
    F_BOOL(invertCameraX),
    F_BOOL(hideTouchWithPad),
    F_BOOL(rumble),
    F_INT(rumbleStrength, 0, 100),
    F_INT(masterVolume, 0, 100),
    F_BOOL(batterySaver),
};

void settings_reset_defaults(void) {
    memset(&gDroidSettings, 0, sizeof(gDroidSettings));
    gDroidSettings.version = SETTINGS_VERSION;
    gDroidSettings.aspect = ASPECT_STRETCH_WIDE;
    gDroidSettings.renderScale = 100;
    gDroidSettings.msaa = 4;
    gDroidSettings.textureFilter = 0;
    gDroidSettings.showFps = false;
    gDroidSettings.touchOpacity = 60;
    gDroidSettings.touchScale = 100;
    gDroidSettings.touchHaptics = true;
    gDroidSettings.gyroCamera = false;
    gDroidSettings.gyroSensitivity = 100;
    gDroidSettings.invertCameraX = false;
    gDroidSettings.hideTouchWithPad = true;
    gDroidSettings.rumble = true;
    gDroidSettings.rumbleStrength = 80;
    gDroidSettings.masterVolume = 100;
    gDroidSettings.batterySaver = true;
}

static void settings_path(char *out, size_t n) {
    snprintf(out, n, "%s/droidnew_settings.ini", platform_data_dir());
}

void settings_load(void) {
    char path[512], line[256];
    FILE *f;
    settings_reset_defaults();
    settings_path(path, sizeof(path));
    f = fopen(path, "r");
    if (f == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char *eq = strchr(line, '=');
        size_t i;
        if (eq == NULL) {
            continue;
        }
        *eq = '\0';
        for (i = 0; i < sizeof(kFields) / sizeof(kFields[0]); i++) {
            const struct Field *fd = &kFields[i];
            if (strcmp(line, fd->key) == 0) {
                int v = atoi(eq + 1);
                if (v < fd->min) v = fd->min;
                if (v > fd->max) v = fd->max;
                if (fd->kind == K_BOOL) {
                    *(bool *) ((char *) &gDroidSettings + fd->offset) = v != 0;
                } else {
                    *(int *) ((char *) &gDroidSettings + fd->offset) = v;
                }
            }
        }
    }
    fclose(f);
}

void settings_save(void) {
    char path[512], tmp[520];
    FILE *f;
    size_t i;
    settings_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (f == NULL) {
        return;
    }
    fprintf(f, "version=%d\n", SETTINGS_VERSION);
    for (i = 0; i < sizeof(kFields) / sizeof(kFields[0]); i++) {
        const struct Field *fd = &kFields[i];
        int v = fd->kind == K_BOOL ? *(bool *) ((char *) &gDroidSettings + fd->offset)
                                   : *(int *) ((char *) &gDroidSettings + fd->offset);
        fprintf(f, "%s=%d\n", fd->key, v);
    }
    fclose(f);
    rename(tmp, path);
}
