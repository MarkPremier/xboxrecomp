/*
 * The console's sound, mixed here (native_sound.h).
 *
 * Three threads' worth of care:
 * - A voice is changed and mixed under its own lock, so a title's call waits
 *   for that voice's block at most (some ten microseconds).
 * - What must happen to all the voices of a sound at once (a start, a pause,
 *   a move, a stream's next packets) is only asked for by the call, under
 *   s_ask, and done at the start of a block.
 * - A stop is done in the call: a title frees the data after it.
 * Lock order: s_ask, then a voice's.
 *
 * What makes a voice sound as it does (its filters, the way it is placed, the
 * resampler and its rate) follows apu_vp.c, xemu's voice processor, and is
 * under its licence: LGPL-2.1-or-later.
 */
#include <emmintrin.h>
#include "apu_state.h"
#include "fpconv.h"
#include "native_effects.h"
#include "native_sound.h"
#include "third_party/samplerate/samplerate.h"

#define BLOCK       NUM_SAMPLES_PER_FRAME
#define MAX_DELAY   HRTF_MAX_DELAY_SAMPLES
#define TAPS        HRTF_NUM_TAPS
#define PLACE_PAST  (MAX_DELAY + TAPS)          /* samples a placed voice looks back */
#define TAIL_KEEP   (1.0f - 1.0f / 64.0f)       /* a stopped voice's level, a sample on */
#define CENTRE_BIN  2

typedef struct Packet { const uint8_t *data; uint32_t samples; } Packet;
typedef struct Slot { Packet packet[XBOX_SOUND_PACKETS]; int count; bool committed, wanted; } Slot;

typedef struct Voice {
    CRITICAL_SECTION lock;
    volatile LONG events;

    /* As set. */
    XboxSoundFormat format;
    bool stream, low_pass, placed, clear_submix;
    int submix;                          /* the bin it plays, -1: its data */
    uint8_t bin[8];
    float volume[8];
    float rate;                          /* output samples for each of its own */
    float cutoff[2], damping[2];
    const uint8_t *data;
    uint32_t end;
    int32_t loop;
    Slot slot[2];

    /* Asked for, done at the next block. */
    bool start, seek, pause;
    uint32_t start_at, seek_to;

    /* As it plays. */
    volatile bool active;
    bool paused, ended;
    int slot_now, packet_now;
    uint32_t position;
    int release, release_left;           /* blocks */
    const uint8_t *decoded_from;         /* the ADPCM block in `decoded` */
    int16_t decoded[65 * 2];
    SRC_STATE *resampler;
    int resampler_type;
    float source[BLOCK][2];
    sv_filter filter[2];
    __m128 taps[2][8], taps_to[2][8];    /* last tap first, and a zero */
    float past[2][PLACE_PAST + BLOCK + 1];
    float delay, delay_to;
    bool settled;                        /* taps and delay have got there */
    float gain[9];                       /* what each volume has reached; the last: the centre */
    bool gain_set;

    /* Where its sound stood at the end of its last block. */
    float level[9];
    uint8_t level_bin[9];
    bool heard, now;
} Voice;

static Voice s_voices[XBOX_SOUND_VOICES];
static CRITICAL_SECTION s_ask;
static bool s_ready;
static volatile LONG s_asked, s_events[XBOX_SOUND_VOICES / 32], s_centre[XBOX_SOUND_VOICES / 32];
static float s_tails[NUM_MIXBINS];       /* what is left of the sounds that stopped */
static float s_headroom[NUM_MIXBINS];
static uint16_t s_submixes[XBOX_SOUND_VOICES]; /* voices that play a bin, feeders before those they feed */
static int s_submix_count;
static int s_mixing = -1;                /* the voice whose lock the mixer holds */
static bool s_applying;

extern int mcpx_apu_resampler_type(void);

static Voice *voice_enter(int v)
{
    if (!s_ready || v < 0 || v >= XBOX_SOUND_VOICES) return NULL;
    EnterCriticalSection(&s_voices[v].lock);
    return &s_voices[v];
}

static void voice_leave(Voice *voice) { LeaveCriticalSection(&voice->lock); }

static void tell(int v, uint32_t events)
{
    qatomic_or(&s_voices[v].events, (LONG)events);
    qatomic_or(&s_events[v / 32], (LONG)(1u << (v % 32)));
}

static void untell(int v, uint32_t events)
{
    qatomic_and(&s_voices[v].events, (LONG)~events);
    if (!s_voices[v].events) {
        qatomic_and(&s_events[v / 32], (LONG)~(1u << (v % 32)));
        if (s_voices[v].events) qatomic_or(&s_events[v / 32], (LONG)(1u << (v % 32)));   /* told meanwhile */
    }
}

static float attenuation(uint16_t volume)
{
    volume &= 0xFFFu;
    return volume == XBOX_SOUND_SILENT ? 0.0f : powf(10.0f, volume / (64.0f * -20.0f));
}

/* ---- the title's side ---- */

static void voice_defaults(Voice *voice)
{
    voice->format = (XboxSoundFormat){0, 16, 1, 1};
    voice->stream = voice->low_pass = voice->placed = voice->clear_submix = false;
    voice->submix = -1;
    memset(voice->bin, 0, sizeof voice->bin);
    memset(voice->volume, 0, sizeof voice->volume);
    voice->rate = 1.0f;
    voice->data = NULL;
    voice->end = 0;
    voice->loop = -1;
    memset(voice->slot, 0, sizeof voice->slot);
    voice->start = voice->seek = voice->pause = false;
    voice->active = voice->paused = voice->ended = false;
    voice->position = 0;
    voice->release = 0;
    voice->decoded_from = NULL;
}

void xbox_sound_reset(void)
{
    if (!s_ready) {
        InitializeCriticalSection(&s_ask);
        for (int v = 0; v < XBOX_SOUND_VOICES; v++) InitializeCriticalSection(&s_voices[v].lock);
        s_ready = true;
    }
    EnterCriticalSection(&s_ask);
    for (int v = 0; v < XBOX_SOUND_VOICES; v++) {
        Voice *voice = voice_enter(v);
        voice_defaults(voice);
        voice->heard = voice->now = voice->gain_set = false;
        voice->events = 0;
        voice_leave(voice);
    }
    for (int b = 0; b < NUM_MIXBINS; b++) { s_headroom[b] = 1.0f; s_tails[b] = 0.0f; }
    for (int i = 0; i < XBOX_SOUND_VOICES / 32; i++) s_events[i] = s_centre[i] = 0;
    s_submix_count = 0;
    s_asked = 0;
    LeaveCriticalSection(&s_ask);
}

void xbox_SoundFormat(int v, const XboxSoundFormat *format)
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    voice->format = *format;
    if (voice->format.channels != 2) voice->format.channels = 1;
    if (voice->format.interleaved < voice->format.channels) voice->format.interleaved = voice->format.channels;
    voice->decoded_from = NULL;
    voice_leave(voice);
}

void xbox_SoundSubmix(int v, int bin, int clear)
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    voice->submix = bin < NUM_MIXBINS ? bin : -1;
    voice->clear_submix = clear != 0;
    voice_leave(voice);
}

void xbox_SoundBins(int v, const uint8_t bin[8])
{
    static const uint8_t k_placed[4] = {6, 8, 7, 9};   /* the left ear's front and back, the right's */
    Voice *voice = voice_enter(v);
    if (!voice) return;
    for (int i = 0; i < 8; i++) voice->bin[i] = v < XBOX_SOUND_PLACED && i < 4 ? k_placed[i] : bin[i] & 31u;
    voice_leave(voice);
}

void xbox_SoundVolumes(int v, const uint16_t volume[8])
{
    float level[8];
    Voice *voice;
    for (int i = 0; i < 8; i++) level[i] = attenuation(volume[i]);
    if (!(voice = voice_enter(v))) return;
    memcpy(voice->volume, level, sizeof level);
    voice_leave(voice);
}

void xbox_SoundPitch(int v, int pitch)
{
    float rate = powf(2.0f, -pitch / 4096.0f);
    Voice *voice = voice_enter(v);
    if (!voice) return;
    voice->rate = rate;
    voice_leave(voice);
}

void xbox_SoundLowPass(int v, int on, const int16_t cutoff[2], const uint16_t damping[2])
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    voice->low_pass = on != 0;
    for (int i = 0; on && i < 2; i++) {
        voice->cutoff[i] = fminf(fmaxf(powf(2.0f, cutoff[i] / 4096.0f), 0.003906f), 1.0f);
        voice->damping[i] = fminf(fmaxf(damping[i] / 32768.0f, 0.079407f), 1.0f);
    }
    voice_leave(voice);
}

void xbox_SoundPlace(int v, const uint8_t *left, const uint8_t *right, int delay)
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    voice->placed = left != NULL && v < XBOX_SOUND_PLACED;
    if (voice->placed) {
        const uint8_t *ear[2] = {left, right};
        float taps[32];
        for (int e = 0; e < 2; e++) {
            taps[TAPS] = 0.0f;
            for (int k = 0; k < TAPS; k++)      /* sign and magnitude */
                taps[TAPS - 1 - k] = (ear[e][k] & 0x80u ? -1.0f : 1.0f) * (ear[e][k] & 0x7Fu) / 128.0f * HRTF_COEFF_SCALE;
            for (int k = 0; k < 8; k++) voice->taps_to[e][k] = _mm_loadu_ps(taps + 4 * k);
        }
        voice->delay_to = fminf(fmaxf((float)delay, -(float)MAX_DELAY), (float)MAX_DELAY);
        voice->settled = false;
    }
    voice_leave(voice);
}

void xbox_SoundHeadroom(int bin, int halvings)
{
    if (bin >= 0 && bin < NUM_MIXBINS) s_headroom[bin] = 1.0f / (float)(1 << (halvings & 7));
}

void xbox_SoundBuffer(int v, const uint8_t *data, uint32_t end, int32_t loop)
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    voice->stream = false;
    voice->data = data;
    voice->end = data ? end : 0;
    voice->loop = loop >= 0 && (uint32_t)loop < end ? loop : -1;
    voice->decoded_from = NULL;
    voice_leave(voice);
}

void xbox_SoundStream(int v)
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    voice->stream = true;
    voice->loop = -1;
    voice_leave(voice);
}

int xbox_SoundPacket(int v, int slot, const uint8_t *data, uint32_t samples)
{
    Voice *voice = voice_enter(v);
    int taken = 0;
    if (!voice) return 0;
    Slot *to = &voice->slot[slot & 1];
    if (!to->committed && !to->wanted && to->count < XBOX_SOUND_PACKETS && data && samples) {
        to->packet[to->count++] = (Packet){data, samples};
        taken = 1;
    }
    voice_leave(voice);
    return taken;
}

void xbox_SoundDrop(int v, int slot)
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    memset(&voice->slot[slot & 1], 0, sizeof voice->slot[0]);
    voice->decoded_from = NULL;
    if (voice->stream && voice->slot_now == (slot & 1)) voice->packet_now = voice->position = 0;
    untell(v, 1u << (slot & 1));
    voice_leave(voice);
}

/* One of the requests that wait for a block. */
#define ASK_EACH(voices, count, ...) do { \
        if (!s_ready) return; \
        EnterCriticalSection(&s_ask); \
        for (int i_ = 0; i_ < (count); i_++) { \
            const int v = (voices)[i_]; \
            Voice *voice = voice_enter(v); \
            if (!voice) continue; \
            __VA_ARGS__ \
            voice_leave(voice); \
        } \
        s_asked = 1; \
        LeaveCriticalSection(&s_ask); \
    } while (0)

void xbox_SoundCommit(const uint16_t *voices, int count, int slot)
{
    ASK_EACH(voices, count, voice->slot[slot & 1].wanted = true; untell(v, 1u << (slot & 1)););
}

/* v out of the submixes' order, and in again before `before`. */
static void submix_order(int v, bool in, int before)
{
    int at = 0, n = 0;
    for (int i = 0; i < s_submix_count; i++)
        if (s_submixes[i] != v) s_submixes[n++] = s_submixes[i];
    s_submix_count = n;
    if (!in) return;
    if (before >= 0)
        for (at = 0; at < n && s_submixes[at] != before; at++) {}
    if (at == n) at = 0;
    memmove(&s_submixes[at + 1], &s_submixes[at], (size_t)(n - at) * sizeof *s_submixes);
    s_submixes[at] = (uint16_t)v;
    s_submix_count = n + 1;
}

void xbox_SoundStart(const uint16_t *voices, int count, uint32_t position, int paused, int before)
{
    ASK_EACH(voices, count,
        voice->active = false;
        voice->start = true;
        voice->start_at = position;
        voice->seek = false;
        voice->pause = paused != 0;
        voice->release = 0;
        qatomic_and(&s_centre[v / 32], (LONG)~(1u << (v % 32)));
        untell(v, XBOX_SOUND_FINISHED);
        submix_order(v, voice->submix >= 0 || before >= 0, before););
}

void xbox_SoundStop(const uint16_t *voices, int count)
{
    for (int i = 0; i < count; i++) {
        Voice *voice = voice_enter(voices[i]);
        if (!voice) continue;
        voice->active = voice->start = false;
        untell(voices[i], XBOX_SOUND_FINISHED);
        voice_leave(voice);
    }
}

void xbox_SoundRelease(const uint16_t *voices, int count, int blocks)
{
    ASK_EACH(voices, count,
        if (voice->active || voice->start) {
            voice->release = blocks > 0 ? blocks : 1;
            voice->release_left = blocks > 0 ? blocks : 0;
        });
}

void xbox_SoundPause(const uint16_t *voices, int count, int paused)
{
    ASK_EACH(voices, count, voice->pause = paused != 0;);
}

void xbox_SoundSeek(const uint16_t *voices, int count, uint32_t position)
{
    ASK_EACH(voices, count,
        if (voice->start) voice->start_at = position;
        else { voice->seek = true; voice->seek_to = position; });
}

uint32_t xbox_SoundPosition(int v)
{
    Voice *voice = voice_enter(v);
    uint32_t at;
    if (!voice) return 0;
    at = voice->start ? voice->start_at : voice->seek ? voice->seek_to : voice->position;
    if (!voice->stream && voice->end && at >= voice->end) at = voice->end - 1;   /* playing out */
    voice_leave(voice);
    return at;
}

void xbox_SoundFree(int v)
{
    if (!s_ready || v < 0 || v >= XBOX_SOUND_VOICES) return;
    EnterCriticalSection(&s_ask);
    {
        Voice *voice = voice_enter(v);
        voice_defaults(voice);
        untell(v, ~0u);
        submix_order(v, false, -1);
        voice_leave(voice);
    }
    LeaveCriticalSection(&s_ask);
}

uint32_t xbox_SoundEvents(int v)
{
    return s_ready && v >= 0 && v < XBOX_SOUND_VOICES ? (uint32_t)s_voices[v].events : 0;
}

void xbox_SoundHeard(int v, uint32_t events)
{
    Voice *voice = voice_enter(v);
    if (!voice) return;
    untell(v, events);
    voice_leave(voice);
}

int xbox_sound_waiting(void)
{
    LONG any = 0;
    for (int i = 0; i < XBOX_SOUND_VOICES / 32; i++) any |= s_events[i];
    return any != 0;
}

void xbox_sound_mark(const uint32_t centre[8])
{
    for (int i = 0; i < XBOX_SOUND_VOICES / 32; i++) InterlockedExchange(&s_centre[i], centre ? (LONG)centre[i] : 0);
}

/* ---- a voice's samples ---- */

/* As many as asked for or as are left before a turn (a loop, a packet's end),
 * which it takes. 0: none, for now or for good (`ended`). */
static int voice_read(int v, Voice *voice, float out[][2], int wanted)
{
    const XboxSoundFormat *f = &voice->format;
    const uint8_t *data = voice->data;
    uint32_t end = voice->end;
    Slot *slot = NULL;
    int n = 0;

    if (voice->stream) {
        slot = &voice->slot[voice->slot_now];
        if (!slot->committed || voice->packet_now >= slot->count) return 0;   /* the title is late */
        data = slot->packet[voice->packet_now].data;
        end = slot->packet[voice->packet_now].samples;
    }
    if (!data || !end) { voice->ended = true; return 0; }

    if (voice->position < end) {
        const int second = f->channels - 1;
        n = (int)(end - voice->position < (uint32_t)wanted ? end - voice->position : (uint32_t)wanted);
        if (f->adpcm) {
            const uint32_t block = 36u * f->interleaved;
            uint32_t left = (uint32_t)n, at = voice->position;
            if (f->interleaved > 2) { voice->ended = true; return 0; }
            while (left) {
                const uint8_t *from = data + at / ADPCM_SAMPLES_PER_BLOCK * block;
                uint32_t first = at % ADPCM_SAMPLES_PER_BLOCK, run = ADPCM_SAMPLES_PER_BLOCK - first;
                if (run > left) run = left;
                if (voice->decoded_from != from) {
                    adpcm_decode_block(voice->decoded, from, block, f->channels);
                    voice->decoded_from = from;
                }
                for (uint32_t i = 0; i < run; i++, out++) {
                    const int16_t *s = &voice->decoded[(first + i) * f->channels];
                    out[0][0] = int16_to_float(s[0]);
                    out[0][1] = int16_to_float(s[second]);
                }
                at += run;
                left -= run;
            }
        } else {
            const uint32_t size = f->bits == 8 ? 1 : f->bits == 16 ? 2 : 4, step = size * f->interleaved;
            const uint8_t *from = data + (size_t)voice->position * step;
            for (int i = 0; i < n; i++, from += step)
                for (int c = 0; c < 2; c++) {
                    const uint8_t *s = from + (c ? second : 0) * size;
                    int32_t wide;
                    int16_t narrow;
                    switch (f->bits) {
                    case 8: out[i][c] = uint8_to_float(*s); break;
                    case 16: memcpy(&narrow, s, 2); out[i][c] = int16_to_float(narrow); break;
                    case 24: memcpy(&wide, s, 4); out[i][c] = int24_to_float(wide); break;
                    default: memcpy(&wide, s, 4); out[i][c] = int32_to_float(wide); break;
                    }
                }
        }
        voice->position += (uint32_t)n;
    }

    if (voice->position >= end) {
        voice->decoded_from = NULL;             /* the title may write there before it is read again */
        if (slot) {
            voice->position = 0;
            if (++voice->packet_now >= slot->count) {
                const int done = voice->slot_now;
                voice->packet_now = 0;
                voice->slot_now ^= 1;
                slot->committed = false;
                slot->count = 0;
                tell(v, 1u << done);
            }
        } else if (voice->loop >= 0) {
            voice->position = (uint32_t)voice->loop;
        } else {
            voice->position = end;
            voice->ended = true;                /* finished once the resampler has given it all out */
        }
    }
    return n;
}

static long voice_source(void *context, float **data)
{
    Voice *voice = context;
    const int v = (int)(voice - s_voices);
    int n = 0;
    while (n < BLOCK && !voice->ended) {
        int got = voice_read(v, voice, &voice->source[n], BLOCK - n);
        if (got <= 0) break;
        n += got;
    }
    if (n < BLOCK && !voice->ended) {           /* a stream with nothing to play: silence */
        memset(&voice->source[n], 0, (size_t)(BLOCK - n) * sizeof voice->source[0]);
        n = BLOCK;
    }
    *data = &voice->source[0][0];
    return n;
}

/* A block of it at 48 kHz; less, with the rest silent, at its end. */
static int voice_resample(Voice *voice, float out[BLOCK][2])
{
    int n = 0;
    for (int tries = 0; n < BLOCK && tries < 5; ) {
        long got = src_callback_read(voice->resampler, voice->rate, BLOCK - n, &out[n][0]);
        if (got < 0) break;
        if (got == 0) { if (voice->ended) break; tries++; }
        n += (int)got;
    }
    if (n < BLOCK) memset(&out[n], 0, (size_t)(BLOCK - n) * sizeof out[0]);
    return n;
}

/* ---- placed in space ---- */

static float sum4(__m128 x)
{
    x = _mm_add_ps(x, _mm_movehl_ps(x, x));
    return _mm_cvtss_f32(_mm_add_ss(x, _mm_shuffle_ps(x, x, 1)));
}

static __m128 taps_over(const __m128 taps[8], const float *past)
{
    __m128 sum = _mm_mul_ps(taps[0], _mm_loadu_ps(past));
    for (int k = 1; k < 8; k++) sum = _mm_add_ps(sum, _mm_mul_ps(taps[k], _mm_loadu_ps(past + 4 * k)));
    return sum;
}

/* Each ear's filter and its delay behind the other, both a hundredth of the
 * way on to where the title last put them with each sample. */
static void voice_place(Voice *voice, float samples[BLOCK][2])
{
    const __m128 step = _mm_set1_ps(HRTF_PARAM_SMOOTH_ALPHA);
    for (int e = 0; e < 2; e++)
        for (int n = 0; n < BLOCK; n++) voice->past[e][PLACE_PAST + n] = samples[n][e];
    for (int n = 0; n < BLOCK; n++) {
        if (!voice->settled) {
            for (int e = 0; e < 2; e++)
                for (int k = 0; k < 8; k++)
                    voice->taps[e][k] = _mm_add_ps(voice->taps[e][k],
                        _mm_mul_ps(step, _mm_sub_ps(voice->taps_to[e][k], voice->taps[e][k])));
            voice->delay += HRTF_PARAM_SMOOTH_ALPHA * (voice->delay_to - voice->delay);
        }
        for (int e = 0; e < 2; e++) {
            const float behind = fmaxf(e ? -voice->delay : voice->delay, 0.0f);
            const int whole = (int)behind;
            const float part = behind - whole;
            /* the last tap's sample first */
            const float *from = &voice->past[e][PLACE_PAST + n - whole - (TAPS - 1)];
            float out = sum4(taps_over(voice->taps[e], from));
            if (part > 0.0f) out += part * (sum4(taps_over(voice->taps[e], from - 1)) - out);
            samples[n][e] = out;
        }
    }
    for (int e = 0; e < 2; e++) memmove(voice->past[e], voice->past[e] + BLOCK, PLACE_PAST * sizeof(float));
    if (!voice->settled) {
        __m128 away = _mm_setzero_ps();
        const __m128 sign = _mm_set1_ps(-0.0f);
        for (int e = 0; e < 2; e++)
            for (int k = 0; k < 8; k++)
                away = _mm_max_ps(away, _mm_andnot_ps(sign, _mm_sub_ps(voice->taps_to[e][k], voice->taps[e][k])));
        if (sum4(away) < 1e-6f && fabsf(voice->delay_to - voice->delay) < 1e-4f) {
            memcpy(voice->taps, voice->taps_to, sizeof voice->taps);
            voice->delay = voice->delay_to;
            voice->settled = true;
        }
    }
}

/* ---- the mix ---- */

/* A voice that is not carrying on from where it stood: its level there dies
 * away, in a millisecond or so, instead of stepping to nothing (a tick). */
static void tail_begin(float bins[NUM_MIXBINS][BLOCK], Voice *voice)
{
    if (!voice->heard) return;
    voice->heard = false;
    for (int b = 0; b < 9; b++) {
        float level = voice->level[b];
        const int bin = voice->level_bin[b];
        if (level == 0.0f) continue;
        for (int i = 0; i < BLOCK; i++) bins[bin][i] += level *= TAIL_KEEP;
        s_tails[bin] += level;
    }
}

static void tails_play(float bins[NUM_MIXBINS][BLOCK])
{
    for (int b = 0; b < NUM_MIXBINS; b++) {
        float level = s_tails[b];
        if (level == 0.0f) continue;
        for (int i = 0; i < BLOCK; i++) bins[b][i] += level *= TAIL_KEEP;
        s_tails[b] = fabsf(level) < 1e-6f ? 0.0f : level;
    }
}

static void mix_ramp(float out[BLOCK], const float in[BLOCK], float from, float to)
{
    const float step = (to - from) / BLOCK;
    if (from == 0.0f && to == 0.0f) return;
    for (int i = 0; i < BLOCK; i++) out[i] += (from + step * (float)(i + 1)) * in[i];
}

static bool marked_centre(int v) { return ((uint32_t)s_centre[v / 32] >> (v % 32) & 1u) != 0; }

static void voice_finish(int v, Voice *voice)
{
    voice->active = false;
    tell(v, XBOX_SOUND_FINISHED);
}

static void voice_mix(int v, Voice *voice, float bins[NUM_MIXBINS][BLOCK])
{
    float samples[BLOCK][2], ear[4][BLOCK], plain[BLOCK];   /* ear: left, right, both, neither used */
    float release = 1.0f, centre = 0.0f, power[2] = {1.0f, 1.0f};
    const bool mono = voice->format.channels == 1, centred = mono && marked_centre(v);
    bool finished = false;

    if (voice->release) {
        if (voice->release_left <= 0) { voice_finish(v, voice); return; }
        release = expf(-6.91f * (1.0f - (float)voice->release_left / voice->release));
        voice->release_left--;
    }

    if (voice->submix >= 0) {
        for (int i = 0; i < BLOCK; i++) samples[i][0] = samples[i][1] = bins[voice->submix][i];
        if (voice->clear_submix) memset(bins[voice->submix], 0, sizeof bins[0]);
    } else {
        finished = voice_resample(voice, samples) < BLOCK && voice->ended;
    }

    if (voice->low_pass)
        for (int c = 0; c < 2; c++) {
            const int from = mono ? 0 : c;
            setup_svf(&voice->filter[c], voice->cutoff[from], voice->damping[from], F_LP);
            for (int i = 0; i < BLOCK; i++)
                samples[i][c] = fminf(fmaxf(run_svf(&voice->filter[c], samples[i][c]), -1.0f), 1.0f);
        }

    if (centred || voice->gain[8] != 0.0f)      /* as it is before it is placed */
        for (int i = 0; i < BLOCK; i++) plain[i] = samples[i][0];
    if (voice->placed) voice_place(voice, samples);
    for (int i = 0; i < BLOCK; i++) {
        ear[0][i] = samples[i][0];
        ear[1][i] = samples[i][1];
        ear[2][i] = 0.5f * (samples[i][0] + samples[i][1]);
    }

    if (!voice->gain_set) tail_begin(bins, voice);          /* restarted while it was heard */
    if (centred && voice->placed)               /* what its filters make of it, by power */
        for (int e = 0; e < 2; e++) {
            power[e] = 0.0f;
            for (int k = 0; k < 8; k++) power[e] += sum4(_mm_mul_ps(voice->taps[e][k], voice->taps[e][k]));
        }

    for (int b = 0; b < 8; b++) {
        const int bin = voice->bin[b];
        float gain = release * voice->volume[b] * (v < XBOX_SOUND_PLACED && b < 4 ? 1.0f : s_headroom[bin]);
        int from;
        if (centred && (bin < 2 || (bin > 3 && bin < 10))) { /* a speaker's, or its submix's: from the centre */
            centre += gain * gain * power[b == 2 || b == 3];
            gain = 0.0f;
        }
        /* A placed voice's first two volumes are the left ear's, the next two
         * the right's; the others take both. A stereo one's take turns. */
        if (voice->placed && mono) from = b < 2 ? 0 : b < 4 ? 1 : 2;
        else from = mono ? 0 : b & 1;
        mix_ramp(bins[bin], ear[from], voice->gain_set ? voice->gain[b] : gain, gain);
        voice->gain[b] = gain;
        voice->level[b] = gain * ear[from][BLOCK - 1];
        voice->level_bin[b] = (uint8_t)bin;
    }
    {   /* RECOMP_SOUND_TRACE=1: a buffer as it starts and now and then, as the
         * emulated chip's mixer (apu_vp.c) tells it, to compare the two. */
        static int trace = -1;
        static unsigned blocks[XBOX_SOUND_VOICES];
        if (trace < 0) trace = getenv("RECOMP_SOUND_TRACE") != NULL;
        if (!voice->gain_set) blocks[v] = 0;
        if (trace && voice->submix < 0 && !voice->stream && voice->data && !(blocks[v]++ % 256u)) {
            uint32_t mark = 0;
            float ears[2] = {0};
            for (int i = 0; i < 64; i++) mark = mark * 31u + voice->data[i];
            for (int e = 0; e < 2; e++)
                for (int k = 0; k < 8; k++) ears[e] += sum4(_mm_mul_ps(voice->taps_to[e][k], voice->taps_to[e][k]));
            fprintf(stderr, "[MIX] v%d data %08X rate %.4f low %.4f/%.3f taps %.4f %.4f delay %.0f bins %d %d %d %d %d %d %d %d "
                    "gain %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n",
                    v, mark, voice->rate, voice->low_pass ? voice->cutoff[0] : 1.0f, voice->low_pass ? voice->damping[0] : 0.0f,
                    voice->placed ? sqrtf(ears[0]) : 0.0f, voice->placed ? sqrtf(ears[1]) : 0.0f, voice->placed ? voice->delay_to : 0.0f,
                    voice->bin[0], voice->bin[1], voice->bin[2], voice->bin[3], voice->bin[4], voice->bin[5], voice->bin[6], voice->bin[7],
                    voice->gain[0], voice->gain[1], voice->gain[2], voice->gain[3], voice->gain[4], voice->gain[5], voice->gain[6], voice->gain[7]);
        }
    }
    voice->level[8] = 0.0f;
    voice->level_bin[8] = CENTRE_BIN;
    if (centred || voice->gain[8] != 0.0f) {
        const float gain = fminf(sqrtf(centre), 1.0f);
        mix_ramp(bins[CENTRE_BIN], plain, voice->gain_set ? voice->gain[8] : gain, gain);
        voice->gain[8] = gain;
        voice->level[8] = gain * plain[BLOCK - 1];
    }
    voice->gain_set = voice->heard = voice->now = true;
    if (finished) voice_finish(v, voice);
}

/* What was asked for since the last block. */
static void apply_asked(void)
{
    if (!s_asked) return;
    EnterCriticalSection(&s_ask);
    s_applying = true;
    s_asked = 0;
    for (int v = 0; v < XBOX_SOUND_VOICES; v++) {
        Voice *voice = voice_enter(v);
        s_mixing = v;
        for (int s = 0; s < 2; s++)
            if (voice->slot[s].wanted) { voice->slot[s].wanted = false; voice->slot[s].committed = true; }
        if (voice->start) {
            const int type = mcpx_apu_resampler_type();
            int error = 0;
            voice->start = voice->ended = false;
            voice->position = voice->start_at;
            voice->slot_now = voice->packet_now = 0;
            voice->decoded_from = NULL;
            memset(voice->filter, 0, sizeof voice->filter);
            memset(voice->past, 0, sizeof voice->past);
            memcpy(voice->taps, voice->taps_to, sizeof voice->taps);   /* it starts in its place */
            voice->delay = voice->delay_to;
            voice->settled = true;
            voice->gain_set = false;
            voice->gain[8] = 0.0f;
            if (voice->resampler && voice->resampler_type != type) voice->resampler = src_delete(voice->resampler);
            if (voice->resampler) src_reset(voice->resampler);
            else voice->resampler = src_callback_new(voice_source, voice->resampler_type = type, 2, &error, voice);
            if (voice->resampler) voice->active = true;
            else { fprintf(stderr, "[SOUND] no resampler: %s\n", src_strerror(error)); tell(v, XBOX_SOUND_FINISHED); }
        }
        if (voice->seek) {
            /* A resampler that has been told of the end reads no more, and
             * would look for its next sample for ever: from the start again. */
            if (voice->ended && voice->resampler) {
                src_reset(voice->resampler);
                voice->gain_set = false;
                voice->gain[8] = 0.0f;
            }
            voice->seek = voice->ended = false;
            voice->position = voice->seek_to;
            voice->decoded_from = NULL;
        }
        voice->paused = voice->pause;
        s_mixing = -1;
        voice_leave(voice);
    }
    s_applying = false;
    LeaveCriticalSection(&s_ask);
}

static void mix_one(int v, float bins[NUM_MIXBINS][BLOCK])
{
    Voice *voice = &s_voices[v];
    if (!voice->active) return;
    EnterCriticalSection(&voice->lock);
    s_mixing = v;
    if (voice->active && !voice->paused) voice_mix(v, voice, bins);
    s_mixing = -1;
    LeaveCriticalSection(&voice->lock);
}

void xbox_sound_mix(float bins[NUM_MIXBINS][BLOCK])
{
    uint8_t submix[XBOX_SOUND_VOICES] = {0};
    uint16_t order[XBOX_SOUND_VOICES];
    int count;

    apply_asked();
    EnterCriticalSection(&s_ask);
    count = s_submix_count;
    memcpy(order, s_submixes, sizeof order);
    LeaveCriticalSection(&s_ask);
    for (int i = 0; i < count; i++) submix[order[i]] = 1;

    tails_play(bins);
    for (int v = 0; v < XBOX_SOUND_VOICES; v++)
        if (!submix[v]) mix_one(v, bins);
    for (int i = 0; i < count; i++) mix_one(order[i], bins);    /* those that play what the others mixed */
    for (int v = 0; v < XBOX_SOUND_VOICES; v++) {
        if (!s_voices[v].now) tail_begin(bins, &s_voices[v]);
        s_voices[v].now = false;
    }
}

/* A fault in the middle of xbox_sound_mix (a title's data gone from under a
 * voice): that voice is stopped, and what the thread held let go. */
void xbox_sound_faulted(void)
{
    if (s_mixing >= 0) {
        Voice *voice = &s_voices[s_mixing];
        fprintf(stderr, "[SOUND] voice %d stopped: its data could not be read\n", s_mixing);
        voice->heard = voice->now = false;
        voice_finish(s_mixing, voice);
        s_mixing = -1;
        LeaveCriticalSection(&voice->lock);
    }
    if (s_applying) { s_applying = false; LeaveCriticalSection(&s_ask); }
}

static int16_t to_sample(float x)
{
    x *= 32768.0f;
    return x >= 32767.0f ? 32767 : x <= -32768.0f ? -32768 : (int16_t)lrintf(x);
}

/* ---- the title's effects on the mix ---- */

#define EFFECT_WORDS 700

static NativeEffects *s_effects, *s_effects_asked;      /* s_ask, as what follows */
static uint8_t s_effect_data[EFFECT_WORDS * 4];
static uint32_t s_effect_first, s_effect_end;           /* the words of it to hand over */

int xbox_SoundEffects(const uint8_t *image, uint32_t size)
{
    NativeEffects *effects = image ? native_effects_new(image, size) : NULL, *unused;
    if (!effects) {
        fprintf(stderr, "[SOUND] the title's effects image is not one known here: no reverb\n");
        return 0;
    }
    EnterCriticalSection(&s_ask);
    unused = s_effects_asked;
    s_effects_asked = effects;
    s_effect_first = s_effect_end = 0;
    LeaveCriticalSection(&s_ask);
    native_effects_free(unused);
    return 1;
}

void xbox_SoundEffectData(uint32_t first, const uint8_t *words, uint32_t count)
{
    if (first >= EFFECT_WORDS || !count) return;
    if (count > EFFECT_WORDS - first) count = EFFECT_WORDS - first;
    EnterCriticalSection(&s_ask);
    /* One stretch: with settings asked for elsewhere and not yet taken, all
     * that lies between is as last given too. */
    memcpy(s_effect_data + first * 4, words, count * 4);
    if (s_effect_first == s_effect_end) { s_effect_first = first; s_effect_end = first + count; }
    else {
        if (first < s_effect_first) s_effect_first = first;
        if (first + count > s_effect_end) s_effect_end = first + count;
    }
    LeaveCriticalSection(&s_ask);
}

static bool effects_play(float bins[NUM_MIXBINS][BLOCK])
{
    int32_t mix[NUM_MIXBINS][BLOCK];
    NativeEffects *unused = NULL;
    EnterCriticalSection(&s_ask);
    if (s_effects_asked) { unused = s_effects; s_effects = s_effects_asked; s_effects_asked = NULL; }
    if (s_effects && s_effect_end > s_effect_first) {
        native_effects_keep(s_effects, s_effect_data);
        native_effects_set(s_effects, s_effect_first, s_effect_data + s_effect_first * 4, s_effect_end - s_effect_first);
    }
    s_effect_first = s_effect_end = 0;
    LeaveCriticalSection(&s_ask);
    native_effects_free(unused);
    if (!s_effects) return false;
    for (int b = 0; b < NUM_MIXBINS; b++)
        for (int i = 0; i < BLOCK; i++) mix[b][i] = (int32_t)(float_to_24b(bins[b][i]) << 8) >> 8;
    native_effects_block(s_effects, mix);
    for (int b = 0; b < 6; b++)
        for (int i = 0; i < BLOCK; i++) bins[b][i] = (float)mix[b][i] / 8388608.0f;
    return true;
}

/* Left, centre, right, left surround, right surround, LFE, as the console's
 * six channels are ordered; and the two. */
void xbox_sound_output(float bins[NUM_MIXBINS][BLOCK], int16_t stereo[BLOCK][2], int16_t six[BLOCK][6])
{
    const float fold = 0.70710678f;
    if (effects_play(bins)) memset(bins[6], 0, 4 * sizeof bins[0]);    /* they are in the speakers' now */
    for (int i = 0; i < BLOCK; i++) {
        const float left = bins[0][i] + bins[6][i], right = bins[1][i] + bins[7][i], centre = bins[2][i];
        const float back_left = bins[4][i] + bins[8][i], back_right = bins[5][i] + bins[9][i];
        const float low = bins[3][i] + 0.5f * (bins[6][i] + bins[7][i] + bins[8][i] + bins[9][i]);
        stereo[i][0] = to_sample(left + fold * (centre + back_left));
        stereo[i][1] = to_sample(right + fold * (centre + back_right));
        six[i][0] = to_sample(left);
        six[i][1] = to_sample(centre);
        six[i][2] = to_sample(right);
        six[i][3] = to_sample(back_left);
        six[i][4] = to_sample(back_right);
        six[i][5] = to_sample(low);
    }
}
