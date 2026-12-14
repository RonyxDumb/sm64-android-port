#ifndef DROID_ABI_HLE_H
#define DROID_ABI_HLE_H

/*
 * DroidNew software audio "RSP": the game's aXxx() command macros are routed
 * straight into droid/src/audio/aspmain.c.  The packet pointer expression is
 * still evaluated (it is usually cmd++), so the game's bookkeeping is intact.
 */
#include <stdint.h>

void dsp_clear_buffer(uint32_t dmem, uint32_t count);
void dsp_set_buffer(uint32_t flags, uint32_t in, uint32_t out, uint32_t count);
void dsp_load_buffer(const void *dram);
void dsp_save_buffer(void *dram);
void dsp_load_adpcm(uint32_t count, const void *dram);
void dsp_set_loop(const void *dram);
void dsp_adpcm_dec(uint32_t flags, void *state);
void dsp_resample(uint32_t flags, uint32_t pitch, void *state);
void dsp_set_volume(uint32_t flags, uint32_t v, uint32_t t, uint32_t r);
void dsp_set_volume32(uint32_t flags, uint32_t v, uint32_t tr);
void dsp_env_mixer(uint32_t flags, void *state);
void dsp_mix(uint32_t flags, uint32_t gain, uint32_t in, uint32_t out);
void dsp_interleave(uint32_t left, uint32_t right);
void dsp_dmem_move(uint32_t in, uint32_t out, uint32_t count);

#undef aSegment
#undef aClearBuffer
#undef aSetBuffer
#undef aLoadBuffer
#undef aSaveBuffer
#undef aLoadADPCM
#undef aSetLoop
#undef aADPCMdec
#undef aResample
#undef aSetVolume
#undef aSetVolume32
#undef aEnvMixer
#undef aMix
#undef aInterleave
#undef aDMEMMove
#undef aPoleFilter

#define aSegment(pkt, s, b) ((void) (pkt))
#define aClearBuffer(pkt, d, c) (dsp_clear_buffer((d), (c)), (void) (pkt))
#define aSetBuffer(pkt, f, i, o, c) (dsp_set_buffer((f), (i), (o), (c)), (void) (pkt))
#define aLoadBuffer(pkt, s) (dsp_load_buffer((const void *) (s)), (void) (pkt))
#define aSaveBuffer(pkt, s) (dsp_save_buffer((void *) (s)), (void) (pkt))
#define aLoadADPCM(pkt, c, d) (dsp_load_adpcm((c), (const void *) (d)), (void) (pkt))
#define aSetLoop(pkt, a) (dsp_set_loop((const void *) (a)), (void) (pkt))
#define aADPCMdec(pkt, f, s) (dsp_adpcm_dec((f), (void *) (s)), (void) (pkt))
#define aResample(pkt, f, p, s) (dsp_resample((f), (p), (void *) (s)), (void) (pkt))
#define aSetVolume(pkt, f, v, t, r) (dsp_set_volume((f), (v), (t), (r)), (void) (pkt))
#define aSetVolume32(pkt, f, v, tr) (dsp_set_volume32((f), (v), (tr)), (void) (pkt))
#define aEnvMixer(pkt, f, s) (dsp_env_mixer((f), (void *) (s)), (void) (pkt))
#define aMix(pkt, f, g, i, o) (dsp_mix((f), (g), (i), (o)), (void) (pkt))
#define aInterleave(pkt, l, r) (dsp_interleave((l), (r)), (void) (pkt))
#define aDMEMMove(pkt, i, o, c) (dsp_dmem_move((i), (o), (c)), (void) (pkt))
#define aPoleFilter(pkt, f, g, s) ((void) (pkt))

#endif
