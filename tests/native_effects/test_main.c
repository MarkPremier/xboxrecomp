/* The native effects against the program they replace, run on the DSP
 * interpreter: the same sound and the same settings must give the same
 * samples. The program is the title's, so it is not here:
 *   native_effects_test dsstdfx.bin program.bin
 * with the title's image and, as the image's code is scrambled, the effects
 * processor's first 0x3674 bytes of memory as DirectSound leaves them for its
 * start. Without them only what needs no program is checked. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu/dsp/dsp.h"
#include "apu/dsp/dsp_cpu.h"
#include "apu/dsp/dsp_dma.h"
#include "apu/dsp/dsp_state.h"
#include "apu/native_effects.h"

static uint8_t s_scratch[0x100000], s_program[0x3674];
static int s_failures;

static void scratch_rw(void *opaque, uint8_t *p, uint32_t at, size_t length, bool out)
{
    (void)opaque;
    if (at + length > sizeof s_scratch) { if (!out) memset(p, 0, length); return; }
    if (out) memcpy(s_scratch + at, p, length); else memcpy(p, s_scratch + at, length);
}

static void fifo_rw(void *opaque, uint8_t *p, unsigned int index, size_t length, bool out)
{
    (void)opaque; (void)index;
    if (!out) memset(p, 0, length);
}

static uint32_t s_random = 1;
static int32_t noise(int32_t peak)
{
    s_random = s_random * 1664525u + 1013904223u;
    return (int32_t)((int64_t)((int32_t)s_random >> 8) * peak >> 23);
}

/* Settings as the title's DirectSound sends them: words 4 to 135, by the
 * mailbox at 0x800 the program looks at each block. */
static void settings(NativeEffects *fx, const uint8_t *image, int kind)
{
    static const int32_t early[3] = {0x2A0, 0x1000, 0x40};
    uint32_t w[132], mailbox[6] = {4, 0x530, 0x1CE8, 132, 2, 0};
    memcpy(w, image + 0x1CE8, sizeof w);
    w[0] = 7;                                    /* running, both effects on, new settings */
    for (int i = 70; i < 88; i++) w[i - 4] = (uint32_t)(early[kind] + 0x130 * (i - 70)) & ~15u;
    w[88 - 4] = 0x4000u + 0x800u * kind;
    for (int i = 99; i < 105; i++) w[i - 4] = 0x300u + 0x111u * (i - 99) * (kind + 1);
    w[97 - 4] = 0x100000u << kind;
    for (int i = 89; i < 97; i++) w[i - 4] = i & 1 ? 0x7FFFFFu >> kind : 0x1000000u - (0x700000u >> kind);
    memcpy(s_scratch + 0x1CE8, w, sizeof w);
    memcpy(s_scratch + 0x800, mailbox, sizeof mailbox);
    native_effects_set(fx, 4, (const uint8_t *)w, 132);
}

static void run_block(DSPState *dsp, int32_t bins[32][32])
{
    for (int b = 0; b < 32; b++)
        for (int i = 0; i < 32; i++) dsp_write_memory(dsp, 'X', 0x1400 + b * 32 + i, (uint32_t)bins[b][i] & 0xFFFFFFu);
    dsp_start_frame(dsp);
    dsp->core.is_idle = false;
    for (int i = 0; i < 200 && !dsp->core.is_idle; i++) dsp_run(dsp, 1000);
}

static void compare(const uint8_t *image, uint32_t size, int32_t peak, const char *what)
{
    DSPState *dsp = dsp_init(NULL, scratch_rw, fifo_rw);
    NativeEffects *fx = native_effects_new(image, size);
    uint64_t differ = 0, heard = 0;
    int32_t worst = 0, first = -1, silence[32][32];
    if (!fx) { printf("FAIL %s: the image was not taken\n", what); s_failures++; return; }
    memset(s_scratch, 0, sizeof s_scratch);
    memcpy(s_scratch, s_program, sizeof s_program);
    dsp_reset(dsp);
    dsp_bootstrap(dsp);
    memset(silence, 0, sizeof silence);
    run_block(dsp, silence);                     /* it loads the effects, and runs them in the second */
    run_block(dsp, silence);
    native_effects_block(fx, silence);
    s_random = 1;
    for (int block = 0; block < 6000; block++) {
        int32_t bins[32][32];
        const bool loud = block % 700 < 350;     /* and left to die away */
        if (block == 1500) settings(fx, image, 1);
        if (block == 1600) settings(fx, image, 2);     /* in the middle of the change */
        if (block == 4500) settings(fx, image, 0);
        for (int b = 0; b < 32; b++)
            for (int i = 0; i < 32; i++) bins[b][i] = loud && b < 11 ? noise(peak) : 0;
        run_block(dsp, bins);
        native_effects_block(fx, bins);
        for (int b = 0; b < 6; b++)
            for (int i = 0; i < 32; i++) {
                const int32_t theirs = (int32_t)(dsp_read_memory(dsp, 'X', 0x1400 + b * 32 + i) << 8) >> 8;
                const int32_t off = abs(theirs - bins[b][i]);
                heard += theirs != 0;
                if (off) { differ++; if (first < 0) first = block; if (off > worst) worst = off; }
            }
    }
    printf("%s %s: %llu samples, %llu not silent, %llu differ (first in block %d, by at most %d of 8388608)\n",
           differ || !heard ? "FAIL" : "ok  ", what, 6000ull * 6 * 32, (unsigned long long)heard,
           (unsigned long long)differ, first, worst);
    if (differ || !heard) s_failures++;
    native_effects_free(fx);
    dsp_destroy(dsp);
}

static uint32_t load(const char *path, uint8_t *to, size_t most)
{
    FILE *f = fopen(path, "rb");
    const uint32_t size = f ? (uint32_t)fread(to, 1, most, f) : 0;
    if (f) fclose(f);
    return size;
}

int main(int argc, char **argv)
{
    static uint8_t image[0x10000];
    if (native_effects_new(image, sizeof image) || native_effects_new(image, 16)) { printf("FAIL an unknown program was taken\n"); s_failures++; }
    else printf("ok   an unknown program is refused\n");
    if (argc > 2) {
        const uint32_t size = load(argv[1], image, sizeof image);
        if (!size || load(argv[2], s_program, sizeof s_program) != sizeof s_program) { printf("FAIL cannot read the program\n"); return 1; }
        compare(image, size, 0x080000, "quiet sound");
        compare(image, size, 0x7FFFFF, "as loud as it gets");
        compare(image, size, 0x000040, "hardly a sound");
    } else printf("--   no image given: not compared with the program\n");
    return s_failures != 0;
}
