/*
 * The console's sound, mixed here: what a title's DirectSound asks its sound
 * chip for, without the chip.
 *
 * The emulated APU (apu_vp.c, apu_dsp.c) runs DirectSound as it was compiled:
 * registers, voice lists in memory, page tables, interrupts, two DSP programs.
 * A title whose DirectSound is overridden at the few functions that touch the
 * hardware can call this instead. A voice is what it was there -- one of 256,
 * mono or stereo, the first 64 placed in space, a buffer or a stream of
 * packets, eight volumes into 32 bins -- but its samples are read where the
 * title keeps them, a stop is over when the call returns, and what has
 * finished is told to a function of the title's (xbox_SoundCreate).
 *
 * The bins' way to the speakers: 0 to 5 are the six speakers, 6 to 9 the
 * placed voices' (front left and right, back left and right), 10 what is sent
 * to the reverb. A title whose effects image is the XDK's standard one hands
 * it over (xbox_SoundEffects) and gets that program's reverb and crosstalk
 * filter, native_effects.c. Without one, the placed bins go to their speakers
 * as they are and half of each to the LFE, and the rest is not heard. Stereo
 * takes the centre and the surrounds at 0.7071.
 */
#pragma once

#include <stdint.h>
#include "apu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XBOX_SOUND_VOICES  256
#define XBOX_SOUND_PLACED  64     /* voices below this are placed in space */
#define XBOX_SOUND_PACKETS 16     /* a stream slot's */
#define XBOX_SOUND_SILENT  0xFFFu /* a volume; the others are -1/64 dB each */

/* The output and its thread, with no emulated chip. `service` is called on
 * that thread, as an interrupt of the console's would be (a guest stack and
 * TIB, no guest thread at raised IRQL), while a voice has something to tell
 * (xbox_SoundEvents). Shut down with mcpx_apu_shutdown. */
MCPXAPUState *xbox_SoundCreate(void (*service)(void));

typedef struct XboxSoundFormat {
    uint8_t adpcm;       /* Xbox ADPCM: 36 bytes for 64 samples of a channel */
    uint8_t bits;        /* otherwise 8, 16, 24 (in 4 bytes) or 32 */
    uint8_t channels;    /* the voice's: 1 or 2 */
    uint8_t interleaved; /* the data's channels, the voice's among them */
} XboxSoundFormat;

/* A voice's settings, playing or not. */
void xbox_SoundFormat(int voice, const XboxSoundFormat *format);
void xbox_SoundSubmix(int voice, int bin, int clear);      /* it plays a bin of the mix (-1: its data) */
void xbox_SoundBins(int voice, const uint8_t bin[8]);      /* a placed voice's first four are fixed */
void xbox_SoundVolumes(int voice, const uint16_t volume[8]);
void xbox_SoundPitch(int voice, int pitch);                /* 4096 an octave, 0: 48 kHz */
void xbox_SoundLowPass(int voice, int on, const int16_t cutoff[2], const uint16_t damping[2]);
void xbox_SoundPlace(int voice, const uint8_t *left, const uint8_t *right, int delay);
                                                           /* 31 taps an ear, sign and magnitude; NULL: not placed */
void xbox_SoundHeadroom(int bin, int halvings);

/* The title's effects image (DownloadEffectsImage): 0 if its program is not
 * known here, and the mix is then as without one. The effects' settings after
 * that, from the word `first` of the reverb's on: the next block has them. */
int  xbox_SoundEffects(const uint8_t *image, uint32_t size);
void xbox_SoundEffectData(uint32_t first, const uint8_t *words, uint32_t count);

/* A buffer, in samples: it plays to `end`, then from `loop` (-1: stops). */
void xbox_SoundBuffer(int voice, const uint8_t *data, uint32_t end, int32_t loop);

/* A stream's two slots of packets, played in turn. A packet joins a slot that
 * has not been committed; a slot is played once it has. */
void xbox_SoundStream(int voice);
int  xbox_SoundPacket(int voice, int slot, const uint8_t *data, uint32_t samples);
void xbox_SoundCommit(const uint16_t *voices, int count, int slot);
void xbox_SoundDrop(int voice, int slot);

/* The voices of one sound together: all of them from the same sample on.
 * `before`: a submix voice this one feeds, or -1. */
void xbox_SoundStart(const uint16_t *voices, int count, uint32_t position, int paused, int before);
void xbox_SoundStop(const uint16_t *voices, int count);    /* their data is not read again */
void xbox_SoundRelease(const uint16_t *voices, int count, int blocks); /* fades, then finishes */
void xbox_SoundPause(const uint16_t *voices, int count, int paused);
void xbox_SoundSeek(const uint16_t *voices, int count, uint32_t position);
uint32_t xbox_SoundPosition(int voice);
void xbox_SoundFree(int voice);

/* What a voice has to tell, until it is told it was heard. */
#define XBOX_SOUND_SLOT0    1u    /* the slot's packets have been played */
#define XBOX_SOUND_SLOT1    2u
#define XBOX_SOUND_FINISHED 4u    /* it came to its end */
uint32_t xbox_SoundEvents(int voice);
void xbox_SoundHeard(int voice, uint32_t events);

/* For apu_core.c's frame thread, a block of 32 samples at a time. */
void xbox_sound_mix(float bins[32][32]);
void xbox_sound_output(float bins[32][32], int16_t stereo[32][2], int16_t six[32][6]);
int  xbox_sound_waiting(void);          /* any events */
void xbox_sound_faulted(void);          /* xbox_sound_mix did not return */
void xbox_sound_mark(const uint32_t centre[8]);   /* mcpx_apu_mark_voices */
void xbox_sound_reset(void);

#ifdef __cplusplus
}
#endif
