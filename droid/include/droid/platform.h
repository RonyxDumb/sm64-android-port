#ifndef DROID_PLATFORM_H
#define DROID_PLATFORM_H

/*
 * Services a host platform (Android or the desktop test harness) provides to
 * the DroidNew runtime.  Everything here is called from the game thread.
 */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Monotonic time in microseconds. */
uint64_t platform_time_us(void);
void platform_sleep_us(uint64_t us);

/* Writable directory for saves/settings (no trailing slash). */
const char *platform_data_dir(void);

/* Path of the user's ROM, or NULL if none has been imported yet. */
const char *platform_rom_path(void);

/* Graphics: GL context is current on the game thread. */
void platform_get_drawable_size(int *w, int *h);
/* Physical screen density in dots per inch (for sizing touch controls). */
float platform_dpi(void);
/* Safe-area insets in pixels (display cutouts / rounded corners). */
void platform_get_safe_insets(int *left, int *top, int *right, int *bottom);
void platform_swap_buffers(void);
/* Ask the display for a refresh rate (Android 11+ frame rate API). */
void platform_set_frame_rate(float fps);

/* Audio: interleaved stereo s16 at 32 kHz. */
void platform_audio_init(int sample_rate);
void platform_audio_push(const int16_t *samples, int frames);
int platform_audio_buffered_frames(void);

/* Haptics: amplitude 0..1, 0 stops. */
void platform_rumble(float amplitude);
/* Short UI tick (touch button feedback). */
void platform_haptic_tick(void);

/* Called once per game frame to pump events.  Returns false when the app must quit. */
bool platform_poll(void);

/* Persist & fetch: platform log. */
void platform_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Battery saver / thermal hint: true when the OS asks us to throttle. */
bool platform_power_save(void);

#ifdef __cplusplus
}
#endif

#endif
