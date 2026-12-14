/*
 * DroidNew desktop test harness (Linux/macOS/Windows via SDL2 + GLES 3.0).
 * Lets the same runtime be developed and debugged without a device.
 *
 *   droidnew <rom.z64> [--data DIR] [--frames N] [--screenshot-every N]
 *            [--shot-dir DIR] [--size WxH] [--script FILE] [--wav FILE]
 *
 * Keyboard: arrows = stick, Shift = walk, X = A, C = B, Z = Z, Enter = Start,
 *           A/S = L/R, I/J/K/L = C-buttons, Esc/F1 = settings menu.
 * --script feeds timed inputs for automated runs:  "<frame> <key> <0|1>".
 */
#include <SDL2/SDL.h>
#include <GLES3/gl3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "droid/platform.h"
#include "droid/runtime.h"

static SDL_Window *sWindow;
static SDL_AudioDeviceID sAudio;
static const char *sRomPath;
static char sDataDir[1024] = ".";
static long sMaxFrames = -1;
static long sShotEvery = 0;
static const char *sShotDir = ".";
static long sFrame;
static bool sHeadless;
static FILE *sWav;
static uint32_t sWavBytes;

struct ScriptEv {
    long frame;
    int key;
    int down;
};
static struct ScriptEv *sScript;
static int sScriptCount, sScriptPos;

uint64_t platform_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

void platform_sleep_us(uint64_t us) {
    if (sHeadless) {
        return; /* run as fast as possible in automated tests */
    }
    usleep((useconds_t) us);
}

const char *platform_data_dir(void) {
    return sDataDir;
}

const char *platform_rom_path(void) {
    return sRomPath;
}

void platform_get_drawable_size(int *w, int *h) {
    SDL_GL_GetDrawableSize(sWindow, w, h);
}

float platform_dpi(void) {
    float d = 0;
    if (SDL_GetDisplayDPI(0, &d, NULL, NULL) != 0 || d < 50) {
        d = 96.0f;
    }
    return d;
}

void platform_get_safe_insets(int *l, int *t, int *r, int *b) {
    *l = *t = *r = *b = 0;
}

static void save_screenshot(void) {
    int w, h, y;
    char path[1200];
    uint8_t *px;
    FILE *f;
    platform_get_drawable_size(&w, &h);
    px = malloc((size_t) w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    snprintf(path, sizeof(path), "%s/frame_%05ld.ppm", sShotDir, sFrame);
    f = fopen(path, "wb");
    if (f != NULL) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (y = h - 1; y >= 0; y--) {
            int x;
            for (x = 0; x < w; x++) {
                fwrite(px + ((size_t) y * w + x) * 4, 1, 3, f);
            }
        }
        fclose(f);
    }
    free(px);
}

void platform_swap_buffers(void) {
    sFrame++;
    if (sShotEvery > 0 && sFrame % sShotEvery == 0) {
        save_screenshot();
    }
    SDL_GL_SwapWindow(sWindow);
}

void platform_set_frame_rate(float fps) {
    (void) fps;
}

void platform_audio_init(int sampleRate) {
    SDL_AudioSpec want, have;
    if (sHeadless) {
        return;
    }
    memset(&want, 0, sizeof(want));
    want.freq = sampleRate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 512;
    sAudio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (sAudio != 0) {
        SDL_PauseAudioDevice(sAudio, 0);
    } else {
        platform_log("audio: %s", SDL_GetError());
    }
}

void platform_audio_push(const int16_t *samples, int frames) {
    if (sWav != NULL) {
        fwrite(samples, 4, (size_t) frames, sWav);
        sWavBytes += (uint32_t) frames * 4;
    }
    if (sAudio != 0) {
        SDL_QueueAudio(sAudio, samples, (Uint32) frames * 4);
    }
}

int platform_audio_buffered_frames(void) {
    if (sAudio == 0) {
        return 1100; /* pretend the device keeps up */
    }
    return (int) (SDL_GetQueuedAudioSize(sAudio) / 4);
}

void platform_rumble(float amplitude) {
    static float last = -1.0f;
    if (amplitude != last) {
        platform_log("rumble: %.2f (frame %ld)", amplitude, sFrame);
        last = amplitude;
    }
}

void platform_haptic_tick(void) {
}

bool platform_power_save(void) {
    return false;
}

void platform_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static int map_key(SDL_Keycode k) {
    switch (k) {
        case SDLK_UP: return DROID_KEY_UP;
        case SDLK_DOWN: return DROID_KEY_DOWN;
        case SDLK_LEFT: return DROID_KEY_LEFT;
        case SDLK_RIGHT: return DROID_KEY_RIGHT;
        case SDLK_x: return DROID_KEY_A;
        case SDLK_c: return DROID_KEY_B;
        case SDLK_z: return DROID_KEY_Z;
        case SDLK_RETURN: return DROID_KEY_START;
        case SDLK_a: return DROID_KEY_L;
        case SDLK_s: return DROID_KEY_R;
        case SDLK_i: return DROID_KEY_CUP;
        case SDLK_k: return DROID_KEY_CDOWN;
        case SDLK_j: return DROID_KEY_CLEFT;
        case SDLK_l: return DROID_KEY_CRIGHT;
        case SDLK_LSHIFT: return DROID_KEY_WALK;
        case SDLK_ESCAPE:
        case SDLK_F1: return DROID_KEY_MENU;
        default: return -1;
    }
}

bool platform_poll(void) {
    SDL_Event e;
    while (sScriptPos < sScriptCount && sScript[sScriptPos].frame <= sFrame) {
        input_keyboard(sScript[sScriptPos].key, sScript[sScriptPos].down != 0);
        sScriptPos++;
    }
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
            case SDL_QUIT:
                return false;
            case SDL_KEYDOWN:
            case SDL_KEYUP:
                if (!e.key.repeat) {
                    int k = map_key(e.key.keysym.sym);
                    if (k >= 0) {
                        input_keyboard(k, e.type == SDL_KEYDOWN);
                    }
                }
                break;
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP:
            case SDL_MOUSEMOTION: {
                int ww, wh, dw, dh;
                float sx, sy;
                SDL_GetWindowSize(sWindow, &ww, &wh);
                SDL_GL_GetDrawableSize(sWindow, &dw, &dh);
                sx = (float) dw / ww;
                sy = (float) dh / wh;
                if (e.type == SDL_MOUSEMOTION) {
                    if (e.motion.state & SDL_BUTTON_LMASK) {
                        input_touch(0, TOUCH_MOVE, e.motion.x * sx, e.motion.y * sy);
                    }
                } else {
                    input_touch(0, e.type == SDL_MOUSEBUTTONDOWN ? TOUCH_DOWN : TOUCH_UP, e.button.x * sx,
                                e.button.y * sy);
                }
                break;
            }
        }
    }
    if (sMaxFrames >= 0 && sFrame >= sMaxFrames) {
        if (sWav != NULL) {
            /* patch the RIFF sizes */
            uint32_t v = 36 + sWavBytes;
            fseek(sWav, 4, SEEK_SET);
            fwrite(&v, 4, 1, sWav);
            fseek(sWav, 40, SEEK_SET);
            fwrite(&sWavBytes, 4, 1, sWav);
            fclose(sWav);
            sWav = NULL;
        }
        return false;
    }
    return true;
}

static void load_script(const char *path) {
    static const char *names[DROID_KEY_COUNT] = {
        "up", "down", "left", "right", "a", "b", "z", "start", "l", "r",
        "cup", "cdown", "cleft", "cright", "walk", "menu",
    };
    FILE *f = fopen(path, "r");
    char key[32];
    long frame;
    int down, cap = 0;
    if (f == NULL) {
        platform_log("cannot open script %s", path);
        return;
    }
    while (fscanf(f, "%ld %31s %d", &frame, key, &down) == 3) {
        int k;
        for (k = 0; k < DROID_KEY_COUNT; k++) {
            if (strcmp(names[k], key) == 0) {
                break;
            }
        }
        if (k == DROID_KEY_COUNT) {
            continue;
        }
        if (sScriptCount == cap) {
            cap = cap ? cap * 2 : 64;
            sScript = realloc(sScript, cap * sizeof(*sScript));
        }
        sScript[sScriptCount].frame = frame;
        sScript[sScriptCount].key = k;
        sScript[sScriptCount].down = down;
        sScriptCount++;
    }
    fclose(f);
}

int main(int argc, char **argv) {
    int i, w = 1280, h = 720;
    SDL_GLContext ctx;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--data") == 0 && i + 1 < argc) {
            snprintf(sDataDir, sizeof(sDataDir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            sMaxFrames = atol(argv[++i]);
            sHeadless = true;
        } else if (strcmp(argv[i], "--screenshot-every") == 0 && i + 1 < argc) {
            sShotEvery = atol(argv[++i]);
        } else if (strcmp(argv[i], "--shot-dir") == 0 && i + 1 < argc) {
            sShotDir = argv[++i];
        } else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            sscanf(argv[++i], "%dx%d", &w, &h);
        } else if (strcmp(argv[i], "--wav") == 0 && i + 1 < argc) {
            static const uint8_t hdr[44] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                                             16, 0, 0, 0, 1, 0, 2, 0, 0x00, 0x7D, 0, 0, 0x00, 0xF4, 0x01, 0,
                                             4, 0, 16, 0, 'd', 'a', 't', 'a', 0, 0, 0, 0 };
            sWav = fopen(argv[++i], "wb");
            if (sWav != NULL) {
                fwrite(hdr, 1, sizeof(hdr), sWav);
            }
        } else if (strcmp(argv[i], "--script") == 0 && i + 1 < argc) {
            load_script(argv[++i]);
        } else {
            sRomPath = argv[i];
        }
    }
    mkdir(sDataDir, 0755);

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetHint(SDL_HINT_OPENGL_ES_DRIVER, "1");
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    sWindow = SDL_CreateWindow("DroidNew (desktop harness)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                               SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (sWindow == NULL) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    ctx = SDL_GL_CreateContext(sWindow);
    if (ctx == NULL) {
        fprintf(stderr, "GL context: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetSwapInterval(sHeadless ? 0 : 1);
    return droid_main();
}
