/*
 * DroidNew - audio interface (AI) emulation.
 *
 * The game hands finished 32 kHz stereo buffers to osAiSetNextBuffer(); we
 * apply the master volume and queue them on the platform's low latency
 * stream (AAudio on Android, SDL on desktop).
 */
#include <stdint.h>

#include "droid/platform.h"
#include "droid/runtime.h"

#define AI_RATE 32000

void aud_init(void) {
    platform_audio_init(AI_RATE);
}

/* Commands are executed immediately by the HLE DSP (see abi_hle.h). */
void aud_run_task(void *cmdList, uint32_t sizeBytes) {
    (void) cmdList;
    (void) sizeBytes;
}

void aud_ai_submit(const int16_t *buf, uint32_t bytes) {
    int16_t tmp[4096];
    int frames = (int) (bytes / 4);
    int vol = gDroidSettings.masterVolume;
    int i;
    if (frames <= 0) {
        return;
    }
    if (frames * 2 > (int) (sizeof(tmp) / sizeof(tmp[0]))) {
        frames = (int) (sizeof(tmp) / sizeof(tmp[0])) / 2;
    }
    for (i = 0; i < frames * 2; i++) {
        tmp[i] = (int16_t) ((int32_t) buf[i] * vol / 100);
    }
    platform_audio_push(tmp, frames);
}

/* Samples still queued beyond one frame, reported like the AI length register. */
int aud_ai_remaining_bytes(void) {
    int queued = platform_audio_buffered_frames();
    int frameSamples = AI_RATE / 60;
    int remaining = queued - frameSamples;
    if (remaining < 0) {
        remaining = 0;
    }
    if (remaining > frameSamples) {
        remaining = frameSamples;
    }
    return remaining * 4;
}
