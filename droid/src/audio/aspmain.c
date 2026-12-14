/*
 * DroidNew - software implementation of the N64 audio microcode (aspMain).
 *
 * Every aXxx() command the synthesis code issues lands here and is executed
 * immediately against an emulated 4 KB DMEM.  Semantics follow the command
 * documentation in include/PR/abi.h.
 */
#include <stdint.h>
#include <string.h>

#include <PR/abi.h>

#include "droid/abi_hle.h"
#include "droid/platform.h"
#include "droid/runtime.h"

#define DMEM_SIZE 0x2000

static union {
    int16_t s[DMEM_SIZE / 2];
    uint8_t b[DMEM_SIZE];
} sDmem;

static int16_t sAdpcmTable[8 * 16 * 8]; /* up to 8 predictors of order 2 (x8 coefs) */
static const int16_t *sLoopState;

static struct {
    uint16_t in, out, count;
    uint16_t dryRight, wetLeft, wetRight;
    int16_t vol[2];
    int16_t target[2];
    int32_t rate[2];
    int16_t dry, wet;
} sBuf;

static inline int16_t clamp16(int32_t v) {
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return (int16_t) v;
}

static inline uint32_t round_up(uint32_t v, uint32_t a) {
    return (v + a - 1) & ~(a - 1);
}

static inline int16_t *dmem16(uint32_t addr) {
    return &sDmem.s[(addr & (DMEM_SIZE - 1)) >> 1];
}

static inline uint8_t *dmem8(uint32_t addr) {
    return &sDmem.b[addr & (DMEM_SIZE - 1)];
}

static void dmem_check(uint32_t addr, uint32_t len) {
    if (addr + len > DMEM_SIZE) {
        platform_log("aspMain: DMEM access out of range %x+%x", addr, len);
    }
}

void dsp_clear_buffer(uint32_t dmem, uint32_t count) {
    count = round_up(count, 16);
    dmem_check(dmem, count);
    memset(dmem8(dmem), 0, count);
}

void dsp_set_buffer(uint32_t flags, uint32_t in, uint32_t out, uint32_t count) {
    if (flags & A_AUX) {
        sBuf.dryRight = (uint16_t) in;
        sBuf.wetLeft = (uint16_t) out;
        sBuf.wetRight = (uint16_t) count;
    } else {
        sBuf.in = (uint16_t) in;
        sBuf.out = (uint16_t) out;
        sBuf.count = (uint16_t) count;
    }
}

void dsp_load_buffer(const void *dram) {
    uint32_t n = round_up(sBuf.count, 8);
    dmem_check(sBuf.in, n);
    memcpy(dmem8(sBuf.in), dram, n);
}

void dsp_save_buffer(void *dram) {
    uint32_t n = round_up(sBuf.count, 8);
    dmem_check(sBuf.out, n);
    memcpy(dram, dmem8(sBuf.out), n);
}

void dsp_load_adpcm(uint32_t count, const void *dram) {
    if (count > sizeof(sAdpcmTable)) {
        count = sizeof(sAdpcmTable);
    }
    memcpy(sAdpcmTable, dram, count);
}

void dsp_set_loop(const void *dram) {
    sLoopState = (const int16_t *) dram;
}

void dsp_dmem_move(uint32_t in, uint32_t out, uint32_t count) {
    count = round_up(count, 16);
    dmem_check(in, count);
    dmem_check(out, count);
    memmove(dmem8(out), dmem8(in), count);
}

/* ------------------------------------------------------------------ ADPCM */

void dsp_adpcm_dec(uint32_t flags, void *state) {
    int16_t *out = dmem16(sBuf.out);
    const uint8_t *in = dmem8(sBuf.in);
    int32_t frames = (int32_t) (round_up(sBuf.count, 32) / 32);
    int16_t hist[16];
    int f;

    if (flags & A_INIT) {
        memset(hist, 0, sizeof(hist));
    } else if ((flags & A_LOOP) && sLoopState != NULL) {
        memcpy(hist, sLoopState, sizeof(hist));
    } else {
        memcpy(hist, state, sizeof(hist));
    }
    /* the previous 16 samples are written first */
    memcpy(out, hist, sizeof(hist));
    out += 16;

    for (f = 0; f < frames; f++) {
        uint8_t header = in[0];
        int32_t scale = header >> 4;
        const int16_t *book = &sAdpcmTable[(header & 0xF) * 16];
        int32_t ix[16];
        int half, i, k;

        for (i = 0; i < 8; i++) {
            int32_t hi = in[1 + i] >> 4;
            int32_t lo = in[1 + i] & 0xF;
            ix[i * 2] = ((hi >= 8) ? hi - 16 : hi) << scale;
            ix[i * 2 + 1] = ((lo >= 8) ? lo - 16 : lo) << scale;
        }
        in += 9;

        for (half = 0; half < 2; half++) {
            int32_t p2 = (half == 0) ? hist[14] : out[6];
            int32_t p1 = (half == 0) ? hist[15] : out[7];
            int32_t *x = &ix[half * 8];
            int16_t *o = out + half * 8;
            for (i = 0; i < 8; i++) {
                int32_t acc = book[i] * p2 + book[8 + i] * p1;
                for (k = 0; k < i; k++) {
                    acc += book[8 + (i - k - 1)] * x[k];
                }
                /* floor(acc / 2048) + x[i] */
                o[i] = clamp16((acc >> 11) + x[i]);
            }
        }
        memcpy(hist, out, sizeof(hist));
        out += 16;
    }
    memcpy(state, hist, sizeof(hist));
}

/* --------------------------------------------------------------- resample */

/* 4-tap cubic (Catmull-Rom) interpolation between s1 and s2. */
static inline int32_t interp4(int32_t s0, int32_t s1, int32_t s2, int32_t s3, uint32_t frac16) {
    float t = (float) frac16 * (1.0f / 65536.0f);
    float a = -0.5f * s0 + 1.5f * s1 - 1.5f * s2 + 0.5f * s3;
    float b = s0 - 2.5f * s1 + 2.0f * s2 - 0.5f * s3;
    float c = -0.5f * s0 + 0.5f * s2;
    float v = ((a * t + b) * t + c) * t + (float) s1;
    return (int32_t) (v >= 0 ? v + 0.5f : v - 0.5f);
}

void dsp_resample(uint32_t flags, uint32_t pitch, void *stateVoid) {
    int16_t *state = (int16_t *) stateVoid;
    int16_t *out = dmem16(sBuf.out);
    int32_t ipos = (int32_t) (sBuf.in >> 1) - 4;
    uint32_t step = (pitch & 0xFFFF) << 1;
    uint32_t frac;
    int32_t n = (int32_t) (round_up(sBuf.count, 16) / 2);
    int16_t *d = sDmem.s;
    int i;

    if (ipos < 0) {
        ipos += DMEM_SIZE / 2;
    }
    if (flags & A_INIT) {
        for (i = 0; i < 4; i++) {
            d[(ipos + i) & (DMEM_SIZE / 2 - 1)] = 0;
        }
        frac = 0;
    } else {
        for (i = 0; i < 4; i++) {
            d[(ipos + i) & (DMEM_SIZE / 2 - 1)] = state[i];
        }
        frac = (uint16_t) state[4];
    }
    for (i = 0; i < n; i++) {
        const int m = DMEM_SIZE / 2 - 1;
        out[i] = clamp16(interp4(d[ipos & m], d[(ipos + 1) & m], d[(ipos + 2) & m], d[(ipos + 3) & m], frac));
        frac += step;
        ipos += (int32_t) (frac >> 16);
        frac &= 0xFFFF;
    }
    for (i = 0; i < 4; i++) {
        state[i] = d[(ipos + i) & (DMEM_SIZE / 2 - 1)];
    }
    state[4] = (int16_t) frac;
}

/* ------------------------------------------------------------ env mixer */

void dsp_set_volume(uint32_t flags, uint32_t v, uint32_t t, uint32_t r) {
    if (flags & A_AUX) {
        sBuf.dry = (int16_t) v;
        sBuf.wet = (int16_t) r;
    } else {
        int lr = (flags & A_LEFT) ? 0 : 1;
        if (flags & A_VOL) {
            sBuf.vol[lr] = (int16_t) v;
        } else {
            sBuf.target[lr] = (int16_t) v;
            sBuf.rate[lr] = (int32_t) ((t << 16) | (r & 0xFFFF));
        }
    }
}

void dsp_set_volume32(uint32_t flags, uint32_t v, uint32_t tr) {
    dsp_set_volume(flags, v, tr >> 16, tr & 0xFFFF);
}

struct EnvState {
    int32_t vol[2];    /* 16.16 */
    int32_t target[2]; /* 16.16 */
    int32_t rate[2];   /* 16.16 multiplier applied every 8 samples */
    int16_t dry, wet;
};

static inline void ramp_step(int32_t *vol, int32_t target, int32_t rate) {
    int64_t v = ((int64_t) *vol * (uint32_t) rate) >> 16;
    if ((uint32_t) rate >= 0x10000) {
        if (v >= target) {
            v = target;
        }
    } else if (v <= target) {
        v = target;
    }
    *vol = (int32_t) v;
}

void dsp_env_mixer(uint32_t flags, void *stateVoid) {
    struct EnvState st;
    int16_t *in = dmem16(sBuf.in);
    int16_t *dl = dmem16(sBuf.out);
    int16_t *dr = dmem16(sBuf.dryRight);
    int16_t *wl = dmem16(sBuf.wetLeft);
    int16_t *wr = dmem16(sBuf.wetRight);
    int n = (int) (round_up(sBuf.count, 16) / 2);
    int aux = (flags & A_AUX) != 0;
    int i, lr;

    if (flags & A_INIT) {
        for (lr = 0; lr < 2; lr++) {
            st.vol[lr] = (int32_t) sBuf.vol[lr] << 16;
            st.target[lr] = (int32_t) sBuf.target[lr] << 16;
            st.rate[lr] = sBuf.rate[lr];
        }
        st.dry = sBuf.dry;
        st.wet = sBuf.wet;
    } else {
        memcpy(&st, stateVoid, sizeof(st));
    }

    for (i = 0; i < n; i++) {
        int32_t s = in[i];
        int32_t l, r;
        if ((i & 7) == 0) {
            ramp_step(&st.vol[0], st.target[0], st.rate[0]);
            ramp_step(&st.vol[1], st.target[1], st.rate[1]);
        }
        l = (s * (st.vol[0] >> 16)) >> 15;
        r = (s * (st.vol[1] >> 16)) >> 15;
        dl[i] = clamp16(dl[i] + ((l * st.dry) >> 15));
        dr[i] = clamp16(dr[i] + ((r * st.dry) >> 15));
        if (aux) {
            wl[i] = clamp16(wl[i] + ((l * st.wet) >> 15));
            wr[i] = clamp16(wr[i] + ((r * st.wet) >> 15));
        }
    }
    memcpy(stateVoid, &st, sizeof(st));
}

void dsp_mix(uint32_t flags, uint32_t gain, uint32_t in, uint32_t out) {
    int16_t *src = dmem16(in);
    int16_t *dst = dmem16(out);
    int32_t g = (int16_t) gain;
    int n = (int) (round_up(sBuf.count, 32) / 2);
    int i;
    (void) flags;
    for (i = 0; i < n; i++) {
        dst[i] = clamp16(dst[i] + ((src[i] * g) >> 15));
    }
}

void dsp_interleave(uint32_t left, uint32_t right) {
    int n = (int) (round_up(sBuf.count, 16) / 2);
    int16_t tmp[DMEM_SIZE / 2];
    int16_t *l = dmem16(left), *r = dmem16(right);
    int i;
    if (n * 2 > DMEM_SIZE / 2) {
        n = DMEM_SIZE / 4;
    }
    for (i = 0; i < n; i++) {
        tmp[i * 2] = l[i];
        tmp[i * 2 + 1] = r[i];
    }
    memcpy(dmem16(sBuf.out), tmp, n * 4);
}
