/*
 * What the XDK's standard effects image (dsstdfx.bin) does to the mix: the
 * reverb of the place the listener is in and the crosstalk filter of the
 * placed voices, without the DSP that ran them.
 *
 * It is the image's program written out in C, in its own numbers: 24-bit
 * fractions, a 56-bit sum, cut or rounded where the program did, so that both
 * give the same samples (tests/native_effects). The settings are the title's:
 * its image holds the first, its DirectSound works out the others from the
 * I3DL2 listener. Samples come 32 at a time; the reverb works at half their
 * rate, 16 at a time.
 *
 * Bin 10 is what voices send to the reverb, which comes back in the placed
 * bins 6 to 9; those, two and two, go through the crosstalk filter into the
 * speakers' 0, 1, 4 and 5.
 */
#include <stdlib.h>
#include <string.h>
#include "native_effects.h"

enum {
    HALF = 16,                     /* samples of the reverb's in a block */
    REVERB = 0x80,                 /* where the program keeps its settings */
    REVERB_WORDS = 0x22A,
    CROSSTALK = REVERB + REVERB_WORDS,
    CROSSTALK_WORDS = 0x5D,
    MEMORY = 0x600,
    BINS = 0x20,
    LINES_FIRST = 0xC000 / 4,      /* the delay lines, in words of its other memory */
    LINES_LAST = 0x68C60 / 4,
    WRITES = 14, READS = 31, BLOCK_WORDS = 7,
    FIRST_WRITE = REVERB + 0xBD,
    FIRST_READ = FIRST_WRITE + WRITES * BLOCK_WORDS,
    IMAGE_STATE = 0x1CD8,          /* bytes */
    IMAGE_CODE = 0x818, IMAGE_CODE_END = 0x1CD4
};

struct NativeEffects {
    int32_t x[MEMORY];             /* its memory */
    int32_t bin[BINS * 32];
    int32_t line[LINES_LAST - LINES_FIRST];
};

/* ---- its arithmetic: fractions in 24 bits, sums with 24 more below ---- */

typedef int64_t sum;

static int32_t word(uint32_t v) { return (int32_t)(v << 8) >> 8; }
static sum whole(int32_t v) { return (sum)v * 0x1000000; }
static sum product(int32_t a, int32_t b) { return (sum)a * b * 2; }

static int32_t cut(sum v)          /* a sum, stored */
{
    v >>= 24;
    return v > 0x7FFFFF ? 0x7FFFFF : v < -0x800000 ? -0x800000 : (int32_t)v;
}

static sum rounded(sum v)          /* to 24 bits, halves to the even */
{
    v += 0x800000;
    if (!(v & 0xFFFFFF)) v &= ~(sum)0x1000000;
    return v & ~(sum)0xFFFFFF;
}

static int32_t *at(NativeEffects *fx, int32_t address)
{
    if (address >= 0x1400) return &fx->bin[(address - 0x1400) & (BINS * 32 - 1)];
    if (address >= 0xC00) return &fx->bin[(address - 0xC00) & (BINS * 32 - 1)];
    return &fx->x[address >= 0 && address <= MEMORY - 128 ? address : 0];
}

/* ---- its passes over 16 samples ---- */

static void add(int32_t *to, const int32_t *from)
{
    for (int i = 0; i < HALF; i++) to[i] = cut(whole(to[i]) + whole(from[i]));
}

static void add_two(int32_t *to, const int32_t *a, const int32_t *b)
{
    for (int i = 0; i < HALF; i++) to[i] = cut(whole(a[i]) + whole(b[i]));
}

static void add_scaled(int32_t *to, const int32_t *from, int32_t gain)
{
    for (int i = 0; i < HALF; i++) to[i] = cut(rounded(whole(to[i]) + product(from[i], gain)));
}

static void scale(int32_t *v, int32_t gain)
{
    for (int i = 0; i < HALF; i++) v[i] = cut(product(v[i], gain));
}

static void low_pass(int32_t *v, int32_t filter[3])     /* its last, how much of it, how much of the new */
{
    for (int i = 0; i < HALF; i++) v[i] = filter[0] = cut(product(filter[1], filter[0]) + product(filter[2], v[i]));
}

static void add_doubled(int32_t *to, const int32_t *from)   /* back at the full rate */
{
    for (int i = 0; i < 2 * HALF; i++) to[i] = cut(whole(to[i]) + whole(from[i >> 1]));
}

/* ---- its delay lines ----
 * A transfer: (next), its kind, 16, the samples' address, where in the line
 * (bytes), the line's start, the line's length less one. */

static void transfer(NativeEffects *fx, int32_t block, int32_t to_line)
{
    int32_t *t = &fx->x[block], *samples = at(fx, t[3]);
    const uint32_t length = ((uint32_t)t[6] + 1u) / 4u, start = (uint32_t)t[5] / 4u - LINES_FIRST;
    uint32_t place = (uint32_t)t[4] / 4u;
    if (!length || start >= LINES_LAST - LINES_FIRST || length > LINES_LAST - LINES_FIRST - start) {
        if (!to_line) memset(samples, 0, HALF * sizeof *samples);
        return;
    }
    if (place >= length) place = 0;
    for (int i = 0; i < HALF; i++) {
        if (to_line) fx->line[start + place] = samples[i];
        else samples[i] = fx->line[start + place];
        if (++place >= length) place = 0;
    }
    t[4] = (int32_t)(place * 4u);
}

static void delay(NativeEffects *fx, int32_t from, int32_t to, int32_t bytes)
{                                  /* a read, so far behind a write */
    const int32_t length = word((uint32_t)fx->x[from + 6]);
    int32_t place = word((uint32_t)fx->x[from + 4] - (uint32_t)bytes) & ~15;
    if (length <= 0) place = place < 0 ? 0 : place;
    while (place < 0) place += length + 1;
    fx->x[to + 4] = place;
}

static void delays(NativeEffects *fx, int32_t from, int32_t to, const int32_t *bytes, int32_t more, int count)
{
    for (int i = 0; i < count; i++) delay(fx, from, to + i * BLOCK_WORDS, cut(whole(bytes[i]) + whole(more)));
}

static void delays_late(NativeEffects *fx)
{
    int32_t *r = &fx->x[REVERB];
    for (int i = 0; i < 4; i++) delays(fx, FIRST_WRITE + i * BLOCK_WORDS, REVERB + 0x17A + 2 * i * BLOCK_WORDS, r + 0x4C + 2 * i, 0, 2);
    for (int i = 0; i < 4; i++) delay(fx, REVERB + 0xF5 + i * BLOCK_WORDS, REVERB + 0x1CE + i * BLOCK_WORDS, r[0x9B + i]);
}

static void delays_early(NativeEffects *fx)
{
    int32_t *r = &fx->x[REVERB];
    delays(fx, FIRST_WRITE, REVERB + 0x11F, r + 0x46, 0, 5);
    delays(fx, FIRST_WRITE, REVERB + 0x142, r + 0x93, r[75], 8);
    for (int i = 0; i < 4; i++) delay(fx, REVERB + 0xD9 + i * BLOCK_WORDS, REVERB + 0x1B2 + i * BLOCK_WORDS, r[0x54 + i]);
    for (int i = 0; i < 2; i++) delay(fx, REVERB + 0x111 + i * BLOCK_WORDS, REVERB + 0x1EA + i * BLOCK_WORDS, r[88]);
}

static void buffers(NativeEffects *fx)     /* one after the other from the first */
{
    int32_t *r = &fx->x[REVERB];
    for (int i = 1; i < READS; i++) r[11 + i] = r[11] + i * HALF;
}

static void reverb_begin(NativeEffects *fx)
{
    int32_t *r = &fx->x[REVERB], *line = &r[42], buffer;
    line[0] = r[0];
    for (int i = 1; i < WRITES; i++) line[2 * i] = line[2 * i - 2] + line[2 * i - 1] + 1;
    buffers(fx);
    memcpy(&r[504], &r[99], 6 * sizeof *r);
    r[526] = -1; r[511] = r[510] = 0;

    for (int i = 0; i < WRITES + READS; i++) {
        int32_t *t = &fx->x[FIRST_WRITE + i * BLOCK_WORDS];
        const int read = i - WRITES;
        const int which = i < WRITES ? i : read < 13 ? 0 : read < 21 ? (read - 13) / 2 : read - 17;
        t[2] = HALF; t[4] = 0;
        t[5] = line[2 * which]; t[6] = line[2 * which + 1];
        buffer = !i ? r[11] : i < 4 ? r[25] + (i - 1) * 2 * HALF : i < 12 ? r[12] + (i - 4) * HALF :
                 i < WRITES ? r[20] + (i - 12) * HALF : r[11] + read * HALF;
        t[3] = buffer;
    }
    delays_early(fx);
    delays_late(fx);
}

/* ---- new settings: the gains slide to theirs in 336 blocks, and the early
 * delays move a few at a time, each faded out and in ---- */

static void gains_slide(NativeEffects *fx)
{
    int32_t *r = &fx->x[REVERB];
    if (r[526] < 0) return;
    if (r[526] == 0x150) {
        memcpy(&r[504], &r[99], 6 * sizeof *r);
        r[526] = -1;
        return;
    }
    r[526]++;
    for (int i = 0; i < 6; i++) {
        const int32_t off = cut(whole(r[504 + i]) - whole(r[99 + i]));
        r[504 + i] = cut(product(off, 0x7C49BA) + whole(r[99 + i]));
    }
}

static void delays_move(NativeEffects *fx)
{
    int32_t *r = &fx->x[REVERB], *samples;
    int32_t *turn = &r[510], *at_sample = &r[511], *step = &r[512], *level = &r[513];
    int32_t *reads = &r[514], *write = &r[515], *write_step = &r[516], *bytes = &r[517];
    if (!*turn) return;
    if (*at_sample == 0x100) {
        *at_sample = 0;
        *turn = word((uint32_t)*turn << 1);
        return;
    }
    if (*at_sample == 0) {
        if (*turn & 1) {                                   /* five first reflections */
            *bytes = REVERB + 0x46; *write = REVERB + 0xBD; *reads = REVERB + 0x11F; *write_step = 0;
        } else if (*turn & 1 << 5) {                       /* eight more */
            *write = REVERB + 0xBD; *reads = REVERB + 0x142; *bytes = REVERB + 0x206; *write_step = 0;
            for (int i = 0; i < 8; i++) r[0x206 + i] = cut(whole(r[0x93 + i]) + whole(r[75]));
        } else if (*turn & 1 << 13) {                      /* four lines' */
            *bytes = REVERB + 0x54; *write = REVERB + 0xD9; *reads = REVERB + 0x1B2; *write_step = BLOCK_WORDS;
        } else if (*turn & 1 << 17) {                      /* the last two */
            *write = REVERB + 0x111; *reads = REVERB + 0x1EA; *bytes = REVERB + 0x206; *write_step = BLOCK_WORDS;
            r[0x206] = r[0x207] = r[88];
        } else if (*turn & 1 << 19) {
            r[526] = -1; *at_sample = *turn = 0;
            return;
        } else {
            *reads += BLOCK_WORDS;
            *write += *write_step;
        }
        *step = -0x10000; *level = 0x7F0000;
    } else if (*at_sample == 0x80) {                       /* silent: it moves */
        const int32_t back = fx->x[*bytes] - 0x40;         /* the transfer to come has moved the write on */
        ++*bytes;
        delay(fx, *write, *reads, back < 0 ? 0 : back);
        *step = 0x10000;
    }
    samples = at(fx, fx->x[*reads + 3]);
    {
        sum b = whole(*level);
        for (int i = 0; i < HALF; i++) {
            samples[i] = cut(product(cut(b), samples[i]));
            b += whole(*step);
        }
        *level = cut(b);
    }
    *at_sample += HALF;
}

/* ---- the reverb ---- */

static void outputs(int32_t *one, int32_t *other, const int32_t gain[2], const int32_t *early,
                    const int32_t *late, const int32_t *both, int32_t late_gain, int32_t both_gain)
{                                  /* a pair of speakers; `other` only where the title has four */
    for (int i = 0; i < HALF; i++) {
        if (!other) {
            sum a = rounded(product(early[HALF + i], gain[1]) + product(early[i], gain[0]));
            a = rounded(a + product(late[HALF + i], late_gain));
            a = rounded(a + product(late[i], late_gain));
            one[i] = cut(rounded(a + product(both[i], both_gain)) * 128);
        } else {
            sum b = product(early[HALF + i], gain[1]), a = product(early[i], gain[0]);
            b = rounded(b + product(late[HALF + i], late_gain));
            a = rounded(a + product(late[i], late_gain));
            b = rounded(b + product(both[i], both_gain));
            a = rounded(a + product(both[i], both_gain));
            other[i] = cut(b * 128);
            one[i] = cut(a * 128);
        }
    }
}

static void reverb(NativeEffects *fx)
{
    int32_t *r = &fx->x[REVERB], *in, *b[42];
    if (!(r[4] & 1)) { r[4] |= 1; reverb_begin(fx); }
    if (r[4] & 4) {                                        /* new settings */
        r[4] &= ~4;
        buffers(fx);
        r[526] = r[511] = 0; r[510] = 1;
        delays_late(fx);
    }
    for (int i = 11; i < 42; i++) b[i] = at(fx, r[i]);
    in = at(fx, r[5]);
    for (int i = 0; i < READS; i++) transfer(fx, FIRST_READ + i * BLOCK_WORDS, 0);

    /* What is sent to it, at half the rate and its brightness cut. */
    scale(in, 0x400000); scale(in + HALF, 0x400000);
    low_pass(in, &r[0x6A]); low_pass(in + HALF, &r[0x6A]);
    for (int i = 0; i < HALF; i++) in[i] = in[2 * i];

    gains_slide(fx);
    delays_move(fx);

    /* The early reflections, and what of them feeds the four lines. */
    for (int i = 0; i < 4; i++) add(b[12 + i], b[11]);
    for (int i = 0; i < 4; i++) add_scaled(b[12] + i * HALF, b[32] + i * HALF, r[0x8F + i]);
    for (int i = 0; i < 8; i++) add_scaled(b[36] + (i >> 1) * HALF, b[16] + i * HALF, r[0x59 + i]);

    /* The late reverb: two loops of all-passes. */
    add_two(b[20], b[25], b[26]);
    add_two(b[20] + HALF, b[24], b[26] + HALF);
    add(b[20], b[28]); add(b[20] + HALF, b[28] + HALF);
    add(b[20], b[31]); add(b[20] + HALF, b[30]);
    add_two(b[22], b[20], b[21]);
    scale(b[22], r[98]);
    scale(b[20], r[97]); scale(b[20] + HALF, r[97]);
    add(b[20], b[40]); add(b[20] + HALF, b[40] + HALF);
    memcpy(b[40], b[20], 2 * HALF * sizeof *in);
    low_pass(b[20], &r[0x82]); low_pass(b[20] + HALF, &r[0x85]);
    for (int i = 0; i < 3; i++) low_pass(b[25] + 2 * i * HALF, &r[0x6D + 3 * i]);

    for (int i = 0; i < 4; i++)                            /* the four lines into each other */
        for (int n = 0; n < HALF; n++) {
            sum a = 0;
            for (int k = 0; k < 4; k++) a = rounded(a + product(b[36][k * HALF + n], r[0x8B - i + k]));
            b[16][i * HALF + n] = cut(a);
        }
    for (int i = 0; i < 4; i++) add(b[16] + i * HALF, b[22]);
    for (int i = 0; i < 4; i++) low_pass(b[16] + i * HALF, &r[0x76 + 3 * i]);
    memcpy(b[11], in, HALF * sizeof *in);

    /* Out, at the full rate. */
    if (r[105] != 4) {
        outputs(b[32], NULL, &r[504], b[12], b[36], b[40], r[508], r[509]);
        outputs(b[33], NULL, &r[506], b[14], b[38], b[41], r[508], r[509]);
    } else {
        const int32_t half = r[509] >> 1;
        outputs(b[32], b[32] + HALF, &r[504], b[12], b[36], b[40], r[508], half);
        outputs(b[34], b[34] + HALF, &r[506], b[14], b[38], b[41], r[508], half);
        add_doubled(at(fx, r[9]), b[34]);
        add_doubled(at(fx, r[10]), b[35]);
    }
    add_doubled(at(fx, r[7]), b[32]);
    add_doubled(at(fx, r[8]), b[33]);

    for (int i = 0; i < WRITES; i++) transfer(fx, FIRST_WRITE + i * BLOCK_WORDS, 1);
}

/* ---- the crosstalk filter: each side less what the other sent it 11 samples ago ---- */

static int32_t crosstalk_pair(int32_t *c, const int32_t *in_a, const int32_t *in_b, int32_t *out_a, int32_t *out_b,
                              int32_t *past_a, int32_t *past_b, int32_t *low, int32_t n)
{
    if (n < 0 || n > 10) n = 0;
    for (int i = 0; i < 2 * HALF; i++) {
        const sum b = product(c[63], low[0]) + product(c[64], past_a[n]);
        const sum a = product(c[63], low[12]) + product(c[64], past_b[n]);
        const int32_t one = in_a[i], other = in_b[i];
        const sum sum_a = a + whole(one), sum_b = b + whole(other);
        low[0] = cut(b); low[12] = cut(a);
        past_a[n] = cut(sum_a); past_b[n] = cut(sum_b);
        out_a[i] = cut((c[4] & 2 ? sum_a : whole(one)) + whole(out_a[i]));
        out_b[i] = cut((c[4] & 2 ? sum_b : whole(other)) + whole(out_b[i]));
        if (++n >= 11) n = 0;
    }
    return n;
}

static void crosstalk(NativeEffects *fx)
{
    int32_t *c = &fx->x[CROSSTALK];
    if (!(c[4] & 1)) { c[4] |= 1; c[63] = 0x7645A1; c[64] = word(0xF88313); }
    c[37] = crosstalk_pair(c, at(fx, c[5]), at(fx, c[6]), at(fx, c[9]), at(fx, c[10]), &c[13], &c[25], &c[24], c[37]);
    c[62] = crosstalk_pair(c, at(fx, c[7]), at(fx, c[8]), at(fx, c[11]), at(fx, c[12]), &c[38], &c[50], &c[49], c[62]);
}

/* ---- for the mixer ---- */

static uint32_t read_word(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

NativeEffects *native_effects_new(const uint8_t *image, uint32_t size)
{
    NativeEffects *fx;
    uint32_t hash = 2166136261u;
    if (size < IMAGE_STATE + 4 * (REVERB_WORDS + CROSSTALK_WORDS)) return NULL;
    for (uint32_t i = IMAGE_CODE; i < IMAGE_CODE_END; i++) hash = (hash ^ image[i]) * 16777619u;
    if (hash != NATIVE_EFFECTS_PROGRAM) return NULL;       /* another program: not known here */
    fx = (NativeEffects *)calloc(1, sizeof *fx);
    if (!fx) return NULL;
    native_effects_set(fx, 0, image + IMAGE_STATE, REVERB_WORDS + CROSSTALK_WORDS);
    return fx;
}

void native_effects_free(NativeEffects *fx) { free(fx); }

void native_effects_set(NativeEffects *fx, uint32_t first, const uint8_t *words, uint32_t count)
{
    for (uint32_t i = 0; i < count && first + i < REVERB_WORDS + CROSSTALK_WORDS; i++)
        fx->x[REVERB + first + i] = word(read_word(words + 4 * i));
}

void native_effects_keep(const NativeEffects *fx, uint8_t *words)
{
    for (int i = 0x6A; i < 0x88; i += 3) memcpy(words + 4 * i, &fx->x[REVERB + i], 4);
}

void native_effects_block(NativeEffects *fx, int32_t bins[32][32])
{
    memcpy(fx->bin, bins, sizeof fx->bin);
    reverb(fx);
    crosstalk(fx);
    memcpy(bins, fx->bin, sizeof fx->bin);
}
