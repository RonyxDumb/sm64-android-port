/*
 * DroidNew - Rumble Pak emulation (Shindou edition rumble logic).
 *
 * The Shindou rumble thread (src/game/rumble_init.c) toggles the motor on and
 * off once per VI to approximate strength with a duty cycle, exactly like the
 * real Rumble Pak.  A phone's vibrator works best with an amplitude, so we
 * measure the duty cycle over a short window and turn it into a smooth
 * amplitude for the platform haptics API.
 */
#include <stdbool.h>
#include <stdint.h>

#include "droid/platform.h"
#include "droid/runtime.h"

#define WINDOW 6 /* VIs (100 ms) */

static uint8_t sHistory[WINDOW];
static int sHistoryPos;
static bool sMotorOn;
static float sLastAmp = -1.0f;

void rumble_motor(bool on) {
    sMotorOn = on;
}

void rumble_vi_update(void) {
    int i, onCount = 0;
    float amp;

    sHistory[sHistoryPos] = sMotorOn ? 1 : 0;
    sHistoryPos = (sHistoryPos + 1) % WINDOW;
    for (i = 0; i < WINDOW; i++) {
        onCount += sHistory[i];
    }

    if (!gDroidSettings.rumble) {
        amp = 0.0f;
    } else {
        /* Square-root curve: weak pulses remain perceptible on LRA motors. */
        float duty = (float) onCount / WINDOW;
        amp = duty > 0.0f ? (0.25f + 0.75f * duty) : 0.0f;
        amp *= gDroidSettings.rumbleStrength / 100.0f;
    }

    if (amp != sLastAmp) {
        float diff = amp - sLastAmp;
        /* avoid flooding the vibrator service with tiny changes */
        if (amp == 0.0f || sLastAmp <= 0.0f || diff > 0.08f || diff < -0.08f) {
            platform_rumble(amp);
            sLastAmp = amp;
        }
    }
}

void rumble_stop_all(void) {
    int i;
    for (i = 0; i < WINDOW; i++) {
        sHistory[i] = 0;
    }
    sMotorOn = false;
    sLastAmp = 0.0f;
    platform_rumble(0.0f);
}
