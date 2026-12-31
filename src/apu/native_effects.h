/* The XDK's standard effects on the mix (native_effects.c). */
#pragma once

#include <stdint.h>

#define NATIVE_EFFECTS_PROGRAM 0x6AAAA1A5u   /* dsstdfx.bin's code, FNV-1a */

typedef struct NativeEffects NativeEffects;

/* From the title's image, as DownloadEffectsImage gets it. NULL: it holds
 * another program. */
NativeEffects *native_effects_new(const uint8_t *image, uint32_t size);
void native_effects_free(NativeEffects *effects);
/* Its settings, from the word `first` of the reverb's on, between blocks. */
void native_effects_set(NativeEffects *effects, uint32_t first, const uint8_t *words, uint32_t count);
/* Its filters' last samples, which are among the settings, put into `words`
 * (the reverb's from the first): new settings then do not cut them off. */
void native_effects_keep(const NativeEffects *effects, uint8_t *words);
/* The mix's 32 bins, 32 samples of 24 bits each. */
void native_effects_block(NativeEffects *effects, int32_t bins[32][32]);
