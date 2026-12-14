/*
 * DroidNew - Android platform layer.
 *
 * The Kotlin side (android/app/src/main/java/dev/droidnew/...) owns the
 * Activity, the SurfaceView, sensors, gamepads and the vibrators.  This file
 * owns the game thread: EGL on the SurfaceView's window, AAudio output and the
 * JNI bridge both ways.
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "droid/platform.h"
#include "droid/runtime.h"

#define LOG_TAG "DroidNew"

/* ------------------------------------------------------------ shared state */

static JavaVM *sVm;
static jobject sBridge;          /* dev.droidnew.NativeBridge instance (global ref) */
static jmethodID sMidRumble, sMidHapticTick, sMidFatal;
static JNIEnv *sGameEnv;         /* JNIEnv of the game thread */

static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sCond = PTHREAD_COND_INITIALIZER;
static ANativeWindow *sPendingWindow;   /* set by the UI thread */
static bool sWindowChanged;
static bool sPaused = true;
static bool sSurfaceReleased = true;    /* game thread has no EGLSurface */
static bool sStarted;
static int sInsets[4];
static float sDpi = 320.0f;
static bool sPowerSave;

static char sDataDir[512];
static char sRomPath[600];

/* game thread only */
static EGLDisplay sDisplay = EGL_NO_DISPLAY;
static EGLContext sContext = EGL_NO_CONTEXT;
static EGLSurface sSurface = EGL_NO_SURFACE;
static EGLConfig sConfig;
static ANativeWindow *sWindow;
static float sFrameRate = 30.0f;

/* ------------------------------------------------------------------- misc */

uint64_t platform_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000ULL + (uint64_t) ts.tv_nsec / 1000ULL;
}

void platform_sleep_us(uint64_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t) (us / 1000000ULL);
    ts.tv_nsec = (long) (us % 1000000ULL) * 1000L;
    nanosleep(&ts, NULL);
}

const char *platform_data_dir(void) {
    return sDataDir;
}

const char *platform_rom_path(void) {
    return sRomPath[0] ? sRomPath : NULL;
}

void platform_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_INFO, LOG_TAG, fmt, ap);
    va_end(ap);
}

float platform_dpi(void) {
    return sDpi;
}

void platform_get_safe_insets(int *l, int *t, int *r, int *b) {
    pthread_mutex_lock(&sLock);
    *l = sInsets[0];
    *t = sInsets[1];
    *r = sInsets[2];
    *b = sInsets[3];
    pthread_mutex_unlock(&sLock);
}

bool platform_power_save(void) {
    return sPowerSave;
}

/* ---------------------------------------------------------------- haptics */

void platform_rumble(float amplitude) {
    static int sLastLevel = -1;
    /* quantise so the vibrator is only re-armed when the strength really changes */
    int level = (int) lrintf(amplitude * 16.0f);
    if (level < 0) level = 0;
    if (level > 16) level = 16;
    if (level == sLastLevel || sGameEnv == NULL || sBridge == NULL) {
        return;
    }
    sLastLevel = level;
    (*sGameEnv)->CallVoidMethod(sGameEnv, sBridge, sMidRumble, (jfloat) (level / 16.0f));
    if ((*sGameEnv)->ExceptionCheck(sGameEnv)) {
        (*sGameEnv)->ExceptionClear(sGameEnv);
    }
}

void platform_haptic_tick(void) {
    if (sGameEnv == NULL || sBridge == NULL) {
        return;
    }
    (*sGameEnv)->CallVoidMethod(sGameEnv, sBridge, sMidHapticTick);
    if ((*sGameEnv)->ExceptionCheck(sGameEnv)) {
        (*sGameEnv)->ExceptionClear(sGameEnv);
    }
}

static void report_fatal(const char *msg) {
    jstring s;
    platform_log("fatal: %s", msg);
    if (sGameEnv == NULL || sBridge == NULL) {
        return;
    }
    s = (*sGameEnv)->NewStringUTF(sGameEnv, msg);
    (*sGameEnv)->CallVoidMethod(sGameEnv, sBridge, sMidFatal, s);
    if ((*sGameEnv)->ExceptionCheck(sGameEnv)) {
        (*sGameEnv)->ExceptionClear(sGameEnv);
    }
}

/* ------------------------------------------------------------------ audio */

#define RING_FRAMES 16384 /* power of two, 32 kHz stereo frames */

static int16_t sRing[RING_FRAMES * 2];
static atomic_uint sRingWrite, sRingRead;
static AAudioStream *sStream;
static int sSourceRate = 32000;
static int sDeviceRate = 48000;
static double sResamplePos;  /* fractional read position (callback thread) */
static atomic_bool sAudioRestart;
static bool sAudioWanted;  /* platform_audio_init has run */
static bool sWasPaused;    /* stream closed because the app went to the background */

static aaudio_data_callback_result_t audio_cb(AAudioStream *stream, void *user, void *audioData, int32_t frames) {
    int16_t *out = audioData;
    unsigned w = atomic_load_explicit(&sRingWrite, memory_order_acquire);
    unsigned r = atomic_load_explicit(&sRingRead, memory_order_relaxed);
    double step = (double) sSourceRate / (double) sDeviceRate;
    int32_t i;
    (void) stream;
    (void) user;

    for (i = 0; i < frames; i++) {
        unsigned avail = w - r;
        if (avail < 2) {
            /* underrun: fade to silence */
            out[i * 2] = out[i * 2 + 1] = 0;
            continue;
        }
        {
            unsigned i0 = r & (RING_FRAMES - 1), i1 = (r + 1) & (RING_FRAMES - 1);
            float f = (float) sResamplePos;
            out[i * 2] = (int16_t) (sRing[i0 * 2] + (sRing[i1 * 2] - sRing[i0 * 2]) * f);
            out[i * 2 + 1] = (int16_t) (sRing[i0 * 2 + 1] + (sRing[i1 * 2 + 1] - sRing[i0 * 2 + 1]) * f);
        }
        sResamplePos += step;
        while (sResamplePos >= 1.0) {
            sResamplePos -= 1.0;
            r++;
        }
    }
    atomic_store_explicit(&sRingRead, r, memory_order_release);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void audio_error_cb(AAudioStream *stream, void *user, aaudio_result_t error) {
    (void) stream;
    (void) user;
    /* e.g. headphones unplugged: the stream must be rebuilt off this thread */
    if (error == AAUDIO_ERROR_DISCONNECTED) {
        atomic_store(&sAudioRestart, true);
    }
}

static void audio_open(void) {
    AAudioStreamBuilder *b;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) {
        platform_log("AAudio unavailable");
        return;
    }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
#if __ANDROID_API__ >= 28
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
#endif
    AAudioStreamBuilder_setDataCallback(b, audio_cb, NULL);
    AAudioStreamBuilder_setErrorCallback(b, audio_error_cb, NULL);
    if (AAudioStreamBuilder_openStream(b, &sStream) != AAUDIO_OK) {
        platform_log("AAudio: openStream failed");
        droid_diag(DIAG_AUDIO, "audio: AAudio stream could not be opened");
        sStream = NULL;
    } else {
        sDeviceRate = AAudioStream_getSampleRate(sStream);
        /* double buffering at burst size keeps latency low without glitches */
        AAudioStream_setBufferSizeInFrames(sStream, AAudioStream_getFramesPerBurst(sStream) * 2);
        {
            aaudio_result_t res = AAudioStream_requestStart(sStream);
            platform_log("AAudio: %d Hz, burst %d, start %d", sDeviceRate, AAudioStream_getFramesPerBurst(sStream),
                         (int) res);
            droid_diag(DIAG_AUDIO, "audio %d Hz, burst %d, %s", sDeviceRate, AAudioStream_getFramesPerBurst(sStream),
                       res == AAUDIO_OK ? "running" : AAudio_convertResultToText(res));
        }
    }
    AAudioStreamBuilder_delete(b);
}

static void audio_close(void) {
    if (sStream != NULL) {
        AAudioStream_requestStop(sStream);
        AAudioStream_close(sStream);
        sStream = NULL;
    }
}

void platform_audio_init(int sampleRate) {
    sSourceRate = sampleRate;
    sAudioWanted = true;
    audio_open();
}

void platform_audio_push(const int16_t *samples, int frames) {
    unsigned w = atomic_load_explicit(&sRingWrite, memory_order_relaxed);
    unsigned r = atomic_load_explicit(&sRingRead, memory_order_acquire);
    int i;
    if (frames > (int) (RING_FRAMES - (w - r))) {
        frames = (int) (RING_FRAMES - (w - r)); /* drop on overflow */
    }
    for (i = 0; i < frames; i++) {
        unsigned idx = (w + (unsigned) i) & (RING_FRAMES - 1);
        sRing[idx * 2] = samples[i * 2];
        sRing[idx * 2 + 1] = samples[i * 2 + 1];
    }
    atomic_store_explicit(&sRingWrite, w + (unsigned) frames, memory_order_release);
}

int platform_audio_buffered_frames(void) {
    if (sStream == NULL) {
        return 1100;
    }
    return (int) (atomic_load(&sRingWrite) - atomic_load(&sRingRead));
}

/* -------------------------------------------------------------------- EGL */

static bool egl_init(void) {
    static const EGLint attribs[] = {
        EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT_KHR */,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_NONE,
    };
    static const EGLint ctxAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLint n = 0;

    sDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (sDisplay == EGL_NO_DISPLAY || !eglInitialize(sDisplay, NULL, NULL)) {
        return false;
    }
    if (!eglChooseConfig(sDisplay, attribs, &sConfig, 1, &n) || n == 0) {
        return false;
    }
    sContext = eglCreateContext(sDisplay, sConfig, EGL_NO_CONTEXT, ctxAttribs);
    return sContext != EGL_NO_CONTEXT;
}

static void apply_frame_rate(void) {
    typedef int32_t (*SetFrameRateFn)(ANativeWindow *, float, int8_t);
    static SetFrameRateFn fn;
    static bool looked;
    if (!looked) {
        fn = (SetFrameRateFn) dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
        looked = true;
    }
    if (fn != NULL && sWindow != NULL) {
        /* 1 = ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE: content is exactly 30 fps */
        fn(sWindow, sFrameRate, 1);
    }
}

static bool surface_create(ANativeWindow *win) {
    sWindow = win;
    sSurface = eglCreateWindowSurface(sDisplay, sConfig, win, NULL);
    if (sSurface == EGL_NO_SURFACE) {
        platform_log("eglCreateWindowSurface failed: 0x%x", eglGetError());
        return false;
    }
    if (!eglMakeCurrent(sDisplay, sSurface, sSurface, sContext)) {
        platform_log("eglMakeCurrent failed: 0x%x", eglGetError());
        return false;
    }
    eglSwapInterval(sDisplay, 1);
    apply_frame_rate();
    return true;
}

static void surface_release(void) {
    if (sDisplay != EGL_NO_DISPLAY) {
        eglMakeCurrent(sDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, sContext);
        if (sSurface != EGL_NO_SURFACE) {
            eglDestroySurface(sDisplay, sSurface);
        }
    }
    sSurface = EGL_NO_SURFACE;
    if (sWindow != NULL) {
        ANativeWindow_release(sWindow);
        sWindow = NULL;
    }
}

void platform_get_drawable_size(int *w, int *h) {
    EGLint ew = 0, eh = 0;
    if (sSurface != EGL_NO_SURFACE) {
        eglQuerySurface(sDisplay, sSurface, EGL_WIDTH, &ew);
        eglQuerySurface(sDisplay, sSurface, EGL_HEIGHT, &eh);
    }
    *w = ew > 0 ? ew : 1280;
    *h = eh > 0 ? eh : 720;
}

void platform_swap_buffers(void) {
    if (sSurface != EGL_NO_SURFACE) {
        eglSwapBuffers(sDisplay, sSurface);
    }
}

void platform_set_frame_rate(float fps) {
    sFrameRate = fps;
    apply_frame_rate();
}

/* Handle pause/resume and surface changes.  Blocks while the app is in the
 * background, so the game simply freezes (like the menu does). */
bool platform_poll(void) {
    bool blocked = false;

    if (atomic_exchange(&sAudioRestart, false) && sAudioWanted) {
        audio_close();
        audio_open();
    }

    pthread_mutex_lock(&sLock);
    for (;;) {
        if (sWindowChanged || sPaused) {
            if (sSurface != EGL_NO_SURFACE || sWindow != NULL) {
                surface_release();
            }
            if (!sSurfaceReleased) {
                sSurfaceReleased = true;
                pthread_cond_broadcast(&sCond);
            }
            if (sPaused && !sWasPaused) {
                sWasPaused = true;
                audio_close();
            }
            if (!blocked) {
                blocked = true;
                platform_rumble(0.0f);
                pthread_mutex_unlock(&sLock);
                settings_save();
                pthread_mutex_lock(&sLock);
            }
            if (sWindowChanged) {
                sWindowChanged = false;
                continue;
            }
        }
        if (!sPaused && sPendingWindow != NULL && sSurface == EGL_NO_SURFACE) {
            ANativeWindow *w = sPendingWindow;
            ANativeWindow_acquire(w);
            pthread_mutex_unlock(&sLock);
            if (!surface_create(w)) {
                surface_release();
                pthread_mutex_lock(&sLock);
                pthread_cond_wait(&sCond, &sLock);
                continue;
            }
            pthread_mutex_lock(&sLock);
            sSurfaceReleased = false;
        }
        if (!sPaused && sSurface != EGL_NO_SURFACE) {
            break;
        }
        pthread_cond_wait(&sCond, &sLock);
    }
    pthread_mutex_unlock(&sLock);

    if (blocked && sWasPaused && !sPaused) {
        sWasPaused = false;
    } else {
        blocked = false;
    }
    if (blocked && sAudioWanted) {
        /* coming back from the background: fresh stream (the device or route may
         * have changed) and drop stale audio so sound doesn't lag */
        audio_close();
        atomic_store(&sRingRead, atomic_load(&sRingWrite));
        audio_open();
    }
    return true;
}

/* -------------------------------------------------------------- game thread */

static void *game_thread(void *arg) {
    JavaVMAttachArgs aa = { JNI_VERSION_1_6, "DroidNewGame", NULL };
    (void) arg;
    (*sVm)->AttachCurrentThread(sVm, &sGameEnv, &aa);

    if (!egl_init()) {
        report_fatal("OpenGL ES 3.0 is not available on this device");
        return NULL;
    }
    /* wait for the first surface before anything touches GL */
    platform_poll();
    switch (droid_main()) {
        case 1:
            report_fatal("rom");
            break;
        case 2:
            report_fatal("assets");
            break;
        default:
            report_fatal("stopped");
            break;
    }
    (*sVm)->DetachCurrentThread(sVm);
    return NULL;
}

/* -------------------------------------------------------------------- JNI */

#define JNI_FN(name) Java_dev_droidnew_NativeBridge_##name

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void) reserved;
    sVm = vm;
    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL JNI_FN(nativeStart)(JNIEnv *env, jobject thiz, jstring dataDir, jstring romPath, jfloat dpi) {
    const char *d, *r;
    pthread_t th;
    pthread_attr_t attr;
    jclass cls;

    if (sStarted) {
        return;
    }
    sStarted = true;
    sBridge = (*env)->NewGlobalRef(env, thiz);
    cls = (*env)->GetObjectClass(env, thiz);
    sMidRumble = (*env)->GetMethodID(env, cls, "rumble", "(F)V");
    sMidHapticTick = (*env)->GetMethodID(env, cls, "hapticTick", "()V");
    sMidFatal = (*env)->GetMethodID(env, cls, "fatal", "(Ljava/lang/String;)V");

    d = (*env)->GetStringUTFChars(env, dataDir, NULL);
    r = (*env)->GetStringUTFChars(env, romPath, NULL);
    snprintf(sDataDir, sizeof(sDataDir), "%s", d);
    snprintf(sRomPath, sizeof(sRomPath), "%s", r);
    (*env)->ReleaseStringUTFChars(env, dataDir, d);
    (*env)->ReleaseStringUTFChars(env, romPath, r);
    sDpi = dpi;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    pthread_create(&th, &attr, game_thread, NULL);
    pthread_attr_destroy(&attr);
}

JNIEXPORT void JNICALL JNI_FN(nativeSetSurface)(JNIEnv *env, jobject thiz, jobject surface) {
    ANativeWindow *win = surface != NULL ? ANativeWindow_fromSurface(env, surface) : NULL;
    struct timespec deadline;
    (void) thiz;

    pthread_mutex_lock(&sLock);
    if (sPendingWindow != NULL) {
        ANativeWindow_release(sPendingWindow);
    }
    sPendingWindow = win;
    sWindowChanged = true;
    pthread_cond_broadcast(&sCond);
    if (win == NULL && sStarted) {
        /* surfaceDestroyed: the game thread must stop using the window first */
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 2;
        while (!sSurfaceReleased) {
            if (pthread_cond_timedwait(&sCond, &sLock, &deadline) != 0) {
                break;
            }
        }
    }
    pthread_mutex_unlock(&sLock);
}

JNIEXPORT void JNICALL JNI_FN(nativeSetPaused)(JNIEnv *env, jobject thiz, jboolean paused) {
    (void) env;
    (void) thiz;
    pthread_mutex_lock(&sLock);
    sPaused = paused != 0;
    pthread_cond_broadcast(&sCond);
    pthread_mutex_unlock(&sLock);
}

JNIEXPORT void JNICALL JNI_FN(nativeSetInsets)(JNIEnv *env, jobject thiz, jint l, jint t, jint r, jint b) {
    (void) env;
    (void) thiz;
    pthread_mutex_lock(&sLock);
    sInsets[0] = l;
    sInsets[1] = t;
    sInsets[2] = r;
    sInsets[3] = b;
    pthread_mutex_unlock(&sLock);
}

JNIEXPORT void JNICALL JNI_FN(nativeSetPowerSave)(JNIEnv *env, jobject thiz, jboolean on) {
    (void) env;
    (void) thiz;
    sPowerSave = on != 0;
}

JNIEXPORT void JNICALL JNI_FN(nativeTouch)(JNIEnv *env, jobject thiz, jint id, jint phase, jfloat x, jfloat y) {
    (void) env;
    (void) thiz;
    input_touch(id, (enum DroidTouchPhase) phase, x, y);
}

JNIEXPORT void JNICALL JNI_FN(nativePadButtons)(JNIEnv *env, jobject thiz, jint mask) {
    (void) env;
    (void) thiz;
    input_gamepad_buttons((uint16_t) mask);
}

JNIEXPORT void JNICALL JNI_FN(nativePadAxes)(JNIEnv *env, jobject thiz, jfloat lx, jfloat ly, jfloat rx, jfloat ry,
                                             jfloat lt, jfloat rt) {
    (void) env;
    (void) thiz;
    input_gamepad_axes(lx, ly, rx, ry, lt, rt);
}

JNIEXPORT void JNICALL JNI_FN(nativePadConnected)(JNIEnv *env, jobject thiz, jboolean connected) {
    (void) env;
    (void) thiz;
    input_gamepad_connected(connected != 0);
}

JNIEXPORT void JNICALL JNI_FN(nativeKey)(JNIEnv *env, jobject thiz, jint key, jboolean down) {
    (void) env;
    (void) thiz;
    input_keyboard(key, down != 0);
}

JNIEXPORT void JNICALL JNI_FN(nativeGyro)(JNIEnv *env, jobject thiz, jfloat pitch, jfloat yaw) {
    (void) env;
    (void) thiz;
    input_gyro(pitch, yaw);
}

JNIEXPORT jboolean JNICALL JNI_FN(nativeWantsGyro)(JNIEnv *env, jobject thiz) {
    (void) env;
    (void) thiz;
    return gDroidSettings.gyroCamera ? JNI_TRUE : JNI_FALSE;
}
