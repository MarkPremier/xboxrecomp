/*
 * MCPX APU Audio Emulation - Public API
 *
 * Extracted from xemu (LGPL v2+), adapted for standalone use.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MCPXAPUState MCPXAPUState;

/* Initialize the APU emulation.
 * ram_ptr: pointer to the base of Xbox physical RAM (64MB).
 * Returns the APU state, or NULL on failure. */
MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
typedef uint8_t *(*APUPhysicalMemoryMapper)(uint64_t physical, uint32_t bytes);
/* The mapper resolves complete DMA extents for VP and DSP reads/writes.
 * A rejected extent is reported and aborts rather than using another bank. */
MCPXAPUState *mcpx_apu_init_standalone_mapped(
    uint8_t *ram_ptr, APUPhysicalMemoryMapper mapper);

/* Shut down and free the APU state. */
void mcpx_apu_shutdown(MCPXAPUState *d);

/* MMIO read from APU register space (addr is offset from 0xFE800000). */
uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size);

/* MMIO write to APU register space (addr is offset from 0xFE800000). */
void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size);

int mcpx_apu_irq_pending(void);

/* The VP's resampling of each voice to 48 kHz: 0 libsamplerate's fastest
 * sinc, as xemu (flat to ~72% of the voice's Nyquist), 1 a longer sinc (flat
 * to ~92%, about three times the CPU). RECOMP_APU_RESAMPLE=fast or high
 * overrides it. A voice takes the change when it next starts. */
void mcpx_apu_set_resample_quality(int high);

/* Voices the title wants from the centre, 256 bits (NULL: none): the centre
 * speaker, or both sides alike with a stereo output, as loud as they were. A
 * voice that starts anew has no mark until this is called again. */
void mcpx_apu_mark_voices(const uint32_t centre[8]);

/* Play a 440Hz test tone through the APU pipeline to verify audio output.
 * Directly programs a voice without going through DirectSound. */
void mcpx_apu_play_test_tone(MCPXAPUState *d);

/* ============================================================
 * Software mixer - DirectSound buffer bridge
 *
 * DirectSound buffers register here. The APU frame thread
 * mixes active buffers directly into the waveOut output,
 * bypassing the VP hardware voice pipeline.
 * ============================================================ */

#define APU_MIXER_MAX_VOICES 64

/* Validate an idle notification at the point the guest consumes it, whether
 * from its ISR or its synchronous audio service. A true result holds that
 * voice stable until idle_end; false means it was restarted or is locked. */
int mcpx_apu_voice_idle_begin(MCPXAPUState *d, uint32_t voice);
void mcpx_apu_voice_idle_end(MCPXAPUState *d, uint32_t voice);

typedef struct APUMixerVoice {
    volatile int     active;       /* 1 = playing, 0 = stopped */
    volatile int     looping;      /* 1 = loop, 0 = one-shot */
    const int16_t   *pcm_data;     /* Pointer to 16-bit PCM samples */
    uint32_t         pcm_bytes;    /* Total buffer size in bytes */
    uint32_t         num_channels;  /* 1=mono, 2=stereo */
    uint32_t         sample_rate;   /* e.g. 22050, 44100, 48000 */
    uint64_t         play_offset; /* Source frame position, 16 fractional bits */
    float            volume;       /* 0.0 to 1.0 */
} APUMixerVoice;

/* Allocate a mixer voice slot. Returns slot index or -1 if full. */
int apu_mixer_alloc_voice(void);

/* Free a mixer voice slot. */
void apu_mixer_free_voice(int slot);

/* Get pointer to a mixer voice for configuration. */
APUMixerVoice *apu_mixer_get_voice(int slot);

/* Seek in PCM bytes (rounded down to a whole frame). Returns 0 if invalid. */
int apu_mixer_set_position(int slot, uint32_t byte_offset);

/* Snapshot playback state under the mixer lock; output pointers may be NULL. */
void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping);

/* Start/resume or stop playback without changing the current position. */
void apu_mixer_play(int slot, int looping);
void apu_mixer_stop(int slot);

#ifdef __cplusplus
}
#endif
