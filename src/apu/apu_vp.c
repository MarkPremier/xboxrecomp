/*
 * MCPX APU Voice Processor - Standalone extraction from xemu
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "native_sound.h"
#include "apu_state.h"
#include "fpconv.h"
#include "../kernel/xbox_memory_layout.h"

/* #define DEBUG_MCPX */

#ifdef DEBUG_MCPX
#define DPRINTF(fmt, ...) fprintf(stderr, fmt, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do { } while (0)
#endif

/* ============================================================
 * Voice list register table
 * ============================================================ */

static const struct {
    hwaddr top, current, next;
} voice_list_regs[] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D }, /* 2D */
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D }, /* 3D */
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP }, /* MP */
};

/* ============================================================
 * Notify status helper
 * ============================================================ */

static void set_notify_status(MCPXAPUState *d, uint32_t v, int notifier,
                              int status)
{
    hwaddr notify_offset = d->regs[NV_PAPU_FENADDR];
    notify_offset += 16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                           v * MCPX_HW_NOTIFIER_COUNT + notifier);
    notify_offset += 15;

    ds_stb(notify_offset, (uint8_t)status);
    ds_stb(notify_offset - 1, 1);

    qatomic_or(&d->regs[NV_PAPU_ISTS],
               NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
}

/* A voice handle, HRTF entry or size the title wrote -- in a register or in
 * the voice structures it edits while the voice processor reads them --
 * checked before it picks an entry of one of the emulator's own tables.
 * Hardware has no such tables, so a stray value there plays a wrong sample
 * for a moment; here, with the asserts compiled out of release builds, it
 * wrote past the table (Turok Evolution's flying level). The access is
 * dropped instead, and the first few are logged. */
static bool out_of_range(const char *what, unsigned int value, unsigned int limit)
{
    static unsigned int reported;
    if (value < limit) return false;
    if (reported < 16) {
        reported++;
        fprintf(stderr, "[APU] %s %u is past the last (%u): ignored\n", what, value, limit - 1);
    }
    return true;
}

/* ============================================================
 * Filter helpers
 * ============================================================ */

static volatile int g_resample_high = -1;

void mcpx_apu_set_resample_quality(int high)
{
    g_resample_high = high != 0;
}

int mcpx_apu_resampler_type(void)
{
    static int forced = -2;
    if (forced == -2) {
        const char *e = getenv("RECOMP_APU_RESAMPLE");
        forced = !e || !*e ? -1 : !_stricmp(e, "high") ? 1 : !_stricmp(e, "fast") ? 0 : -1;
        if (forced >= 0)
            fprintf(stderr, "[APU] RECOMP_APU_RESAMPLE=%s\n", forced ? "high" : "fast");
    }
    int high = forced >= 0 ? forced : g_resample_high > 0;
    return high ? SRC_SINC_MEDIUM_QUALITY : SRC_SINC_FASTEST;
}

static void voice_reset_filters(MCPXAPUState *d, uint16_t v)
{
    if (out_of_range("voice", v, MCPX_HW_MAX_VOICES)) return;
    memset(&d->vp.filters[v].svf, 0, sizeof(d->vp.filters[v].svf));
    hrtf_filter_clear_history(&d->vp.filters[v].hrtf);
    d->vp.filters[v].gain_set = false;     /* it starts at its volume */
    if (d->vp.filters[v].resampler &&
        d->vp.filters[v].resampler_type != mcpx_apu_resampler_type()) {
        /* The quality changed: the voice starts on the new converter. */
        src_delete(d->vp.filters[v].resampler);
        d->vp.filters[v].resampler = NULL;
    }
    if (d->vp.filters[v].resampler) {
        src_reset(d->vp.filters[v].resampler);
    }
    d->vp.filters[v].resample_source_ended = false;
}

static bool voice_should_mute(uint16_t v)
{
    bool m = (g_dbg_voice_monitor >= 0) && (v != g_dbg_voice_monitor);
    return m || mcpx_apu_debug_is_muted(v);
}

/* ============================================================
 * Utility functions
 * ============================================================ */

static float clampf(float v, float mn, float mx)
{
    if (v < mn) return mn;
    if (v > mx) return mx;
    return v;
}

/* The 3D voices' HRTF filter (the title's own impulse responses, set with
 * SET_HRIR): on, as on the console and in xemu, unless RECOMP_APU_HRTF=0.
 * Without it a 3D sound reached its bins unplaced (mono) and at the level of
 * its unfiltered samples. */
static bool apu_hrtf_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_HRTF");
        on = (e && *e) ? (atoi(e) != 0) : 1;
    }
    return on != 0;
}

static float attenuate(uint16_t vol)
{
    vol &= 0xFFF;
    return (vol == 0xFFF) ? 0.0f : powf(10.0f, vol / (64.0f * -20.0f));
}

/* ============================================================
 * Voice register accessors (read/write voice struct in RAM)
 * ============================================================ */

static uint32_t voice_get_mask(MCPXAPUState *d, uint16_t voice_handle,
                               hwaddr offset, uint32_t mask)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    return (ds_ldl(voice + offset) & mask) >>
           ctz32(mask);
}

static void voice_set_mask(MCPXAPUState *d, uint16_t voice_handle,
                           hwaddr offset, uint32_t mask, uint32_t val)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    uint32_t v = ds_ldl(voice + offset) & ~mask;
    ds_stl(voice + offset, v | ((val << ctz32(mask)) & mask));
}

/* ============================================================
 * Voice off / lock
 * ============================================================ */

/* Event-level tracing for intermittent effects: a start without a matching
 * first-mix line identifies a silent voice, rather than host output loss. */
static bool voice_trace_pending[MCPX_HW_MAX_VOICES];
static bool voice_event_trace(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("RECOMP_APU_EVENT_TRACE");
        enabled = value && *value && *value != '0';
    }
    return enabled != 0;
}

static void trace_voice_event(MCPXAPUState *d, uint16_t v, const char *event)
{
    if (!voice_event_trace()) return;
    fprintf(stderr, "[APU-EVENT] %s v%u tick=%u ba=%06X cbo=%u ebo=%u state=%08X fmt=%08X pending=%d\n",
            event, v, (unsigned)d->ep_frame_div,
            voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA),
            voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO),
            voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO),
            voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, 0xFFFFFFFFu),
            voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu), voice_trace_pending[v]);
}

/* mcpx_apu_mark_voices: those from the centre. */
static volatile LONG g_marks[8];

void mcpx_apu_mark_voices(const uint32_t centre[8])
{
    xbox_sound_mark(centre);       /* a title's served by native_sound.c */
    for (int i = 0; i < 8; i++) InterlockedExchange(&g_marks[i], centre ? (LONG)centre[i] : 0);
}

static bool voice_marked(uint16_t v) { return ((uint32_t)g_marks[v / 32] >> (v % 32) & 1u) != 0; }

static void voice_unmark(uint16_t v)
{
    if (voice_marked(v)) qatomic_and(&g_marks[v / 32], ~(1u << (v % 32)));
}

static void voice_off(MCPXAPUState *d, uint16_t v)
{
    if (out_of_range("voice", v, MCPX_HW_MAX_VOICES)) return;
    trace_voice_event(d, v, "off");
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);

    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    int notifier = MCPX_HW_NOTIFIER_SSLA_DONE;
    if (stream) {
        notifier += d->vp.ssl[v].ssl_index & 1;
    }
    set_notify_status(d, v, notifier, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

/* Voices the title has stopped and not heard back about: a bit each. */
static volatile LONG g_stopped[MCPX_HW_MAX_VOICES / 32];

static bool voice_stopped(uint16_t v) { return ((uint32_t)g_stopped[v / 32] >> (v % 32) & 1u) != 0; }

/* Wait only for this voice's current slice before granting the guest's lock.
 * An atomic bit alone let the VP keep advancing a locked active voice, or
 * finish an old slice after VOICE_ON reset its position and resampler.
 * Taking d->lock here instead would wait for every voice and DSP/output work. */
static void voice_lock(MCPXAPUState *d, uint16_t v, bool lock)
{
    if (out_of_range("voice", v, MCPX_HW_MAX_VOICES)) return;
    uint64_t mask = 1ULL << (v % 64);
    volatile LONG64 *word = (volatile LONG64 *)&d->vp.voice_locked[v / 64];
    qemu_mutex_lock(&d->vp.voice_guard[v]);
    if (lock) {
        InterlockedOr64(word, (LONG64)mask);
    } else {
        InterlockedAnd64(word, (LONG64)~mask);
    }
    qemu_mutex_unlock(&d->vp.voice_guard[v]);
    if (!lock && voice_stopped(v)) mcpx_apu_wake(d);
}

static bool is_voice_locked(MCPXAPUState *d, uint16_t v)
{
    if (out_of_range("voice", v, MCPX_HW_MAX_VOICES)) return false;
    uint64_t mask = 1ULL << (v % 64);
    return (qatomic_read(&d->vp.voice_locked[v / 64]) & mask) != 0;
}

/* PIO writes run on the title thread while an idle trap waits for its ISR.
 * A stop followed immediately by a restart can therefore make that trap
 * stale. Retiring it afterwards unlinks the newly playing voice, leaving
 * it ACTIVE but unreachable by the VP until another start relinks it.
 * Validate at the guest handler itself: DirectSound also services traps
 * synchronously through KeSynchronizeExecution, outside our IRQ delivery. */
int mcpx_apu_voice_idle_begin(MCPXAPUState *d, uint32_t v)
{
    if (!d || v >= MCPX_HW_MAX_VOICES) return 0;
    qemu_mutex_lock(&d->vp.voice_guard[v]);
    if (is_voice_locked(d, (uint16_t)v) ||
        voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE)) {
        trace_voice_event(d, (uint16_t)v, "stale-idle");
        qemu_mutex_unlock(&d->vp.voice_guard[v]);
        return 0;
    }
    return 1;
}

void mcpx_apu_voice_idle_end(MCPXAPUState *d, uint32_t voice)
{
    if (d && voice < MCPX_HW_MAX_VOICES) qemu_mutex_unlock(&d->vp.voice_guard[voice]);
}

/* ============================================================
 * HRIR coefficient setter
 * ============================================================ */

/* The coefficients are sign and magnitude, not two's complement: the title's
 * read "13 11 -3 -5 -1 -5 -6 2 10" that way and "13 11 -125 -123 -127 -123
 * -122 2 10" the other, which made every small negative one nearly full scale
 * and each 3D sound's filter a noise (issue #51: muddy, garbled). */
static void set_hrir_coeff_tar(MCPXAPUState *d, int channel, int coeff_idx,
                               uint8_t value)
{
    int entry = d->vp.hrtf.current_entry;
    if (out_of_range("HRTF entry", (unsigned int)entry, HRTF_ENTRY_COUNT)) return;
    d->vp.hrtf.entries[entry].hrir[channel][coeff_idx] =
        (value & 0x80 ? -1.0f : 1.0f) * (value & 0x7F) / 128.0f;
}

/* ============================================================
 * Front-End method dispatch
 * ============================================================ */

static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    unsigned int slot;
    bool trapped = (d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
                   == NV_PAPU_FECTL_FEMETHMODE_TRAPPED;

    /* A trapped front end has stopped on FEDECMETH/FEDECPARAM until the
     * driver's ISR reads them and resumes it (FECTL). Hardware processes no
     * further method meanwhile; here the title's PIO writes still execute,
     * but must not overwrite the trapped pair. They did: DirectSound's ISR
     * reads the method, then the parameter, with the APU lock dropped, and
     * paired SE2FE_IDLE_VOICE with the voice handle of a VOICE_OFF the game
     * thread was issuing -- retiring a voice the game was tearing down
     * (Turok Evolution: crash in sub_001B34BF under ISR 0x1B29D8). A second
     * idle voice waits for the next frame's list walk instead; it is still
     * in the list, so nothing is lost.
     *
     * The pair is written only by the trap itself (SE2FE_IDLE_VOICE below),
     * which is the only time the ISR reads it (sub_001B28BB checks FECTL's
     * trap reason first). Every method used to record itself there unless it
     * saw the front end trapped, but the title's methods arrive on its own
     * thread, without the APU lock, while the frame thread's list walk traps:
     * one that checked just before the trap and wrote just after it left
     * IDLE_VOICE paired with the title's argument. The ISR then retired
     * whichever voice that argument named -- one still playing -- onto
     * DirectSound's finished list; the title freed it later, and the DPC's
     * drain (sub_001B22DA) called through the reused memory. */
    if (trapped && method == SE2FE_IDLE_VOICE)
        return;
    unsigned int selected_handle, list;

    switch (method) {
    case NV1BA0_PIO_VOICE_LOCK:
        voice_lock(d, (uint16_t)d->regs[NV_PAPU_FECV], argument & 1);
        break;

    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        d->regs[NV_PAPU_FEAV] = argument;
        break;

    case NV1BA0_PIO_VOICE_ON: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        if (out_of_range("voice", selected_handle, MCPX_HW_MAX_VOICES)) break;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);
        voice_unmark((uint16_t)selected_handle);
        qatomic_and(&g_stopped[selected_handle / 32], ~(1u << (selected_handle % 32)));

        if (voice_event_trace()) {
            voice_trace_pending[selected_handle] = true;
            trace_voice_event(d, (uint16_t)selected_handle, "on");
        }
        list = GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST);
        if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
            unsigned int top_reg = voice_list_regs[list - 1].top;
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           d->regs[top_reg]);
            d->regs[top_reg] = selected_handle;
        } else {
            unsigned int antecedent_voice =
                GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE);
            assert(antecedent_voice != 0xFFFF);

            uint32_t next_handle = voice_get_mask(
                d, (uint16_t)antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           next_handle);
            voice_set_mask(d, (uint16_t)antecedent_voice,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           selected_handle);
        }

        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
        d->vp.ssl[selected_handle].ssl_seg = 0;
        d->vp.ssl[selected_handle].ssl_index = 0;

        unsigned int ea_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVA);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR, ea_start);
        if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, delay_time * 16);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, 0);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, hold_time * 16);
        }

        unsigned int ef_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVF);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR, ef_start);
        if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, delay_time * 16);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, 0);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVF, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, hold_time * 16);
        }

        voice_reset_filters(d, (uint16_t)selected_handle);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_RELEASE: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        if (out_of_range("voice", selected_handle, MCPX_HW_MAX_VOICES)) break;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        trace_voice_event(d, (uint16_t)selected_handle, "release");
        uint16_t rr;
        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EACOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_OFF:
        selected_handle = argument & NV1BA0_PIO_VOICE_OFF_HANDLE;
        if (out_of_range("voice", selected_handle, MCPX_HW_MAX_VOICES)) break;
        qemu_mutex_lock(&d->vp.voice_guard[selected_handle]);
        voice_off(d, (uint16_t)selected_handle);
        qemu_mutex_unlock(&d->vp.voice_guard[selected_handle]);
        /* The frame thread reports it now if it is between frames
         * (mcpx_apu_vp_report_stopped). */
        qatomic_or(&g_stopped[selected_handle / 32], 1u << (selected_handle % 32));
        mcpx_apu_wake(d);
        break;

    case NV1BA0_PIO_VOICE_PAUSE:
        selected_handle = argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE;
        if (out_of_range("voice", selected_handle, MCPX_HW_MAX_VOICES)) break;
        qemu_mutex_lock(&d->vp.voice_guard[selected_handle]);
        voice_set_mask(d, (uint16_t)selected_handle,
                       NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        trace_voice_event(d, (uint16_t)selected_handle, argument & NV1BA0_PIO_VOICE_PAUSE_ACTION ? "pause" : "resume");
        qemu_mutex_unlock(&d->vp.voice_guard[selected_handle]);
        break;

    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
        d->vp.hrtf.current_entry =
            GET_MASK(argument, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        break;

    case NV1BA0_PIO_SET_CURRENT_VOICE:
        d->regs[NV_PAPU_FECV] = argument;
        break;

    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_VBIN, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV0, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV1, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVF, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF, argument);
        break;

    case NV1BA0_PIO_SET_VOICE_TAR_HRTF: {
        int handle = GET_MASK(argument, NV1BA0_PIO_SET_VOICE_TAR_HRTF_HANDLE);
        int current_voice = d->regs[NV_PAPU_FECV];
        voice_set_mask(d, (uint16_t)current_voice,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE, handle);
        if (current_voice < MCPX_HW_MAX_3D_VOICES &&
            handle != HRTF_NULL_HANDLE &&
            !out_of_range("HRTF entry", (unsigned int)handle, HRTF_ENTRY_COUNT)) {
            hrtf_filter_set_target_params(&d->vp.filters[current_voice].hrtf,
                                          d->vp.hrtf.entries[handle].hrir,
                                          d->vp.hrtf.entries[handle].itd);
        }
        break;
    }

    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFF, argument);
        {
            /* RECOMP_APU_VOL_TRACE: a 2D voice's volume as the title sets
             * it, and the code addresses on the guest stack then (who set it). */
            static int trace = -1;
            if (trace < 0) trace = getenv("RECOMP_APU_VOL_TRACE") != NULL;
            if (trace && d->regs[NV_PAPU_FECV] >= MCPX_HW_MAX_3D_VOICES) {
                extern RECOMP_TLS uint32_t g_esp;
                extern ptrdiff_t g_xbox_mem_offset;
                char callers[256];
                int n = 0, i;
                callers[0] = 0;
                for (i = 0; i < 96 && n < 200; i++) {
                    uint32_t word = *(volatile uint32_t *)((uintptr_t)(g_esp + 4u * i) + g_xbox_mem_offset);
                    if (word >= 0x11000 && word < 0x1F0000)
                        n += snprintf(callers + n, sizeof callers - n, " %X", word);
                }
                fprintf(stderr, "[VOL] v%u VOLA %08X (vol0 %.1f dB) stack:%s\n", d->regs[NV_PAPU_FECV], argument,
                        (argument & 0xFFF) / 64.0f, callers);
            }
        }
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                       (argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSL_START,
                       NV_PAVS_VOICE_CUR_PSL_START_BA, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_NEXT,
                       NV_PAVS_VOICE_PAR_NEXT_EBO, argument);
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.inbuf_sge_handle * 8;
        ds_stl(sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle =
            argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.outbuf_sge_handle * 8;
        ds_stl(sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_VOICE_SSL_A: {
        int ssl = 0;
        int current_voice = d->regs[NV_PAPU_FECV];
        if (out_of_range("voice", (unsigned int)current_voice, MCPX_HW_MAX_VOICES)) break;
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int ssl = 1;
        int current_voice = d->regs[NV_PAPU_FECV];
        if (out_of_range("voice", (unsigned int)current_voice, MCPX_HW_MAX_VOICES)) break;
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_SSL: {
        assert((argument & 0x3f) == 0);
        assert(argument < (MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE));
        d->vp.ssl_base_page = argument;
        break;
    }

    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        d->vp.hrtf_submix[0] = (uint8_t)((argument >> 0) & 0x1f);
        d->vp.hrtf_submix[1] = (uint8_t)((argument >> 8) & 0x1f);
        d->vp.hrtf_submix[2] = (uint8_t)((argument >> 16) & 0x1f);
        d->vp.hrtf_submix[3] = (uint8_t)((argument >> 24) & 0x1f);
        break;

    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        d->vp.hrtf_headroom = (uint8_t)(argument & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT);
        break;

    case SE2FE_IDLE_VOICE:
        if (d->regs[NV_PAPU_FETFORCE1] & NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE) {
            trace_voice_event(d, (uint16_t)argument, "idle-trap");
            /* The pair first, then the trap that makes the ISR read it, in
             * one store that is also a barrier (see the top of fe_method). */
            uint32_t fectl = d->regs[NV_PAPU_FECTL];
            fectl &= ~(NV_PAPU_FECTL_FEMETHMODE | NV_PAPU_FECTL_FETRAPREASON);
            fectl |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED | NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
            d->regs[NV_PAPU_FEDECMETH] = method;
            d->regs[NV_PAPU_FEDECPARAM] = argument;
            InterlockedExchange((volatile LONG *)&d->regs[NV_PAPU_FECTL], (LONG)fectl);
            d->set_irq = true;
        }
        break;

    default:
        /* Handle range-based cases that can't use case ranges in MSVC */
        if (method >= NV1BA0_PIO_SET_HRIR && method < NV1BA0_PIO_SET_HRIR_X) {
            slot = (method - NV1BA0_PIO_SET_HRIR) / 4;   /* set_hrir_coeff_tar checks the entry */
            uint8_t left0 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT0);
            uint8_t right0 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT0);
            uint8_t left1 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT1);
            uint8_t right1 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT1);
            int coeff_idx = slot * 2;
            set_hrir_coeff_tar(d, 0, coeff_idx, left0);
            set_hrir_coeff_tar(d, 1, coeff_idx, right0);
            set_hrir_coeff_tar(d, 0, coeff_idx + 1, left1);
            set_hrir_coeff_tar(d, 1, coeff_idx + 1, right1);
        } else if (method == NV1BA0_PIO_SET_HRIR_X) {
            if (out_of_range("HRTF entry", d->vp.hrtf.current_entry, HRTF_ENTRY_COUNT)) break;
            uint8_t left30 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_LEFT30);
            uint8_t right30 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_RIGHT30);
            int16_t itd = (int16_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_ITD);
            set_hrir_coeff_tar(d, 0, 30, left30);
            set_hrir_coeff_tar(d, 1, 30, right30);
            d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd = s6p9_to_float(itd);
        } else if (method >= NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET &&
                   method < NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH + 8 * 64) {
            assert((method & 0x3) == 0);
            hwaddr addr = d->regs[NV_PAPU_VPSSLADDR]
                          + (d->vp.ssl_base_page * 8)
                          + (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET);
            ds_stl(addr, argument);
        } else if (method >= NV1BA0_PIO_SET_SUBMIX_HEADROOM &&
                   method <= NV1BA0_PIO_SET_SUBMIX_HEADROOM + 4 * (NUM_MIXBINS - 1)) {
            assert((method & 3) == 0);
            slot = (method - NV1BA0_PIO_SET_SUBMIX_HEADROOM) / 4;
            d->vp.submix_headroom[slot] =
                (uint8_t)(argument & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT);
        } else if ((method >= NV1BA0_PIO_SET_OUTBUF_BA &&
                    method < NV1BA0_PIO_SET_OUTBUF_BA + 32) ||
                   (method >= NV1BA0_PIO_SET_OUTBUF_LEN &&
                    method < NV1BA0_PIO_SET_OUTBUF_LEN + 32)) {
            /* Outbuf base/length - ignore for now */
        } else {
            /* Unknown method - silently ignore */
            DPRINTF("Unknown FE method: 0x%08X arg=0x%08X\n", method, argument);
        }
        break;
    }
}

/* ============================================================
 * VP MMIO read/write (exposed to apu_core.c)
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    (void)opaque; (void)size;

    switch (addr) {
    case NV1BA0_PIO_FREE:
        return 0x80; /* Always pretend queue is empty */
    default:
        break;
    }
    return 0;
}

void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    (void)size;

    /* Dispatch known methods through fe_method */
    fe_method(d, (uint32_t)addr, (uint32_t)val);
}

/* ============================================================
 * SGE data pointer resolution
 * ============================================================ */

static hwaddr get_data_ptr(hwaddr sge_base, unsigned int max_sge, uint32_t addr)
{
    unsigned int entry = addr / TARGET_PAGE_SIZE;
    assert(entry <= max_sge);
    uint32_t prd_address =
        ds_ldl(sge_base + entry * 4 * 2);
    return prd_address + addr % TARGET_PAGE_SIZE;
}

/* ============================================================
 * Envelope processing
 * ============================================================ */

static float voice_step_envelope(MCPXAPUState *d, uint16_t v, uint32_t reg_0,
                           uint32_t reg_a, uint32_t rr_reg, uint32_t rr_mask,
                           uint32_t lvl_reg, uint32_t lvl_mask,
                           uint32_t count_mask, uint32_t cur_mask)
{
    uint8_t cur = (uint8_t)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask);
    switch (cur) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF:
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        return 1.0f;

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0x00);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 0.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t attack_rate =
            (uint16_t)voice_get_mask(d, v, reg_0, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);
        float value;
        if (attack_rate == 0) {
            value = 255.0f;
        } else {
            if (count <= (uint32_t)(attack_rate * 16)) {
                value = (count * 0xFF) / (float)(attack_rate * 16);
            } else {
                value = 255.0f;
            }
        }
        voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        if (count == (uint32_t)(attack_rate * 16)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            count = hold_time * 16;
        } else {
            count++;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t decay_rate =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
            count = decay_rate * 16;
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 1.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t decay_rate =
            (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        float value;
        if (decay_rate == 0) {
            value = 0.0f;
        } else {
            value = 255.0f * powf(0.99988799f, (decay_rate * 16 - count) *
                                                   4096.0f / decay_rate);
        }
        if (value <= (sustain_level + 0.2f) || (value > 255.0f)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
            voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN: {
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0x00);
        voice_set_mask(d, v, lvl_reg, lvl_mask, sustain_level);
        return sustain_level / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t release_rate = (uint16_t)voice_get_mask(d, v, rr_reg, rr_mask);
        if (release_rate == 0) count = 0;
        float value = 0;
        if (count == 0) {
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, ++cur);
        } else {
            float pos = clampf(1 - count / (release_rate * 16.0f), 0, 1);
            uint8_t lvl = (uint8_t)voice_get_mask(d, v, lvl_reg, lvl_mask);
            value = powf((float)M_E, -6.91f * pos) * lvl;
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE:
        if (count_mask == NV_PAVS_VOICE_CUR_ECNT_EACOUNT) {
            voice_off(d, v);
        }
        return 0.0f;

    default:
        fprintf(stderr, "[APU] Unknown envelope state 0x%x\n", cur);
        return 0.0f;
    }
}

/* ============================================================
 * Sample fetching from voice buffers
 * ============================================================ */

static int voice_get_samples(MCPXAPUState *d, uint32_t v, float samples[][2],
                       int num_samples_requested)
{
    if (out_of_range("voice", v, MCPX_HW_MAX_VOICES)) return -1;
    bool stereo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int sample_size = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_sizes[4] = { 1, 2, 0, 4 };
    unsigned int container_size_index = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned int container_size = container_sizes[container_size_index];
    bool stream = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    bool paused = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;
    bool loop = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                               NV_PAVS_VOICE_CFG_FMT_LOOP) != 0;
    uint32_t ebo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);
    unsigned int samples_per_block =
        1 + voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    bool persist = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_PERSIST) != 0;

    int ssl_index = 0, ssl_seg = 0, page = 0, count = 0;
    int seg_len = 0, seg_cs = 0, seg_spb = 0, seg_s = 0;
    hwaddr segment_offset = 0;
    uint32_t segment_length = 0;
    size_t block_size;

    int adpcm_block_index = -1;
    uint32_t adpcm_block[36 * 2 / 4];
    int16_t adpcm_decoded[65 * 2];

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);

    if (paused) return -1;

    if (stream) {
        if (!persist) {
            int eacur = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                       NV_PAVS_VOICE_PAR_STATE_EACUR);
            if (eacur < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
                voice_off(d, (uint16_t)v);
                return -1;
            }
        }

        assert(!loop);
        ssl_index = d->vp.ssl[v].ssl_index;
        ssl_seg = d->vp.ssl[v].ssl_seg;
        page = d->vp.ssl[v].base[ssl_index] + ssl_seg;
        count = d->vp.ssl[v].count[ssl_index];

        if (count == 0) {
            voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            d->vp.ssl[v].ssl_seg = 0;
            if (!persist) {
                d->vp.ssl[v].ssl_index = 0;
                voice_off(d, (uint16_t)v);
            } else {
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE +
                                  d->vp.ssl[v].ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
            return -1;
        }

        hwaddr addr = d->regs[NV_PAPU_VPSSLADDR] + page * 8;
        segment_offset = ds_ldl(addr);
        segment_length = ds_ldl(addr + 4);
        /* A stream segment outside RAM: DirectSound's packet table (SSL)
         * reads as garbage. Say which entry, of which table, and what the
         * table holds around it -- the first few times. */
        if (segment_offset >= 0x08000000u) {
            static unsigned reported;
            if (reported < 6) {
                reported++;
                fprintf(stderr, "[APU-SSL] voice %d: ssl %d seg %d (base %u count %u) page %d of table %08X: "
                                "entry %08X %08X; voices %08X, sge %08X\n",
                        v, ssl_index, ssl_seg, (unsigned)d->vp.ssl[v].base[ssl_index],
                        (unsigned)d->vp.ssl[v].count[ssl_index], page,
                        (unsigned)d->regs[NV_PAPU_VPSSLADDR], (unsigned)segment_offset,
                        (unsigned)segment_length, (unsigned)d->regs[NV_PAPU_VPVADDR],
                        (unsigned)d->regs[NV_PAPU_VPSGEADDR]);
                for (int k = page - 4 < 0 ? 0 : page - 4; k < page + 4; k++)
                    fprintf(stderr, "[APU-SSL]   page %d: %08X %08X\n", k,
                            ds_ldl(d->regs[NV_PAPU_VPSSLADDR] + k * 8),
                            ds_ldl(d->regs[NV_PAPU_VPSSLADDR] + k * 8 + 4));
                fflush(stderr);
            }
        }
        assert(segment_offset != 0);
        assert(segment_length != 0);
        seg_len = (segment_length >> 0) & 0xffff;
        seg_cs = (segment_length >> 16) & 3;
        seg_spb = (segment_length >> 18) & 0x1f;
        seg_s = (segment_length >> 23) & 1;
        container_size_index = seg_cs;
        if (seg_cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) {
            sample_size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        }
        assert(seg_len > 0);
        ebo = seg_len - 1;
    }

    bool adpcm =
        (container_size_index == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM);

    if (adpcm) {
        block_size = 36;
    } else {
        block_size = container_size;
    }
    /* An ADPCM block is 36 bytes a channel and samples_per_block is the
     * channel count; adpcm_block holds two. A larger count (a voice read
     * mid-update) copied up to 1152 bytes over this function's stack. */
    if (adpcm && out_of_range("ADPCM channel count", samples_per_block, 3)) return -1;
    block_size *= samples_per_block;

    int sample_count = 0;
    for (; (sample_count < num_samples_requested) && (cbo <= ebo);
         sample_count++, cbo++) {
        if (adpcm) {
            unsigned int block_index = cbo / ADPCM_SAMPLES_PER_BLOCK;
            unsigned int block_position = cbo % ADPCM_SAMPLES_PER_BLOCK;
            if (adpcm_block_index != (int)block_index) {
                uint32_t linear_addr = block_index * (uint32_t)block_size;
                if (stream) {
                    hwaddr addr = segment_offset + linear_addr;
                    mcpx_apu_ram_copy(addr, adpcm_block, (uint32_t)block_size);
                } else {
                    linear_addr += ba;
                    for (unsigned int word_index = 0;
                         word_index < (9 * samples_per_block); word_index++) {
                        hwaddr addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                                   0xFFFFFFFF, linear_addr);
                        adpcm_block[word_index] =
                            ldl_le_phys(address_space_memory, addr);
                        linear_addr += 4;
                    }
                }
                adpcm_decode_block(adpcm_decoded, (uint8_t *)adpcm_block,
                                   block_size, channels);
                adpcm_block_index = block_index;
            }

            samples[sample_count][0] =
                int16_to_float(adpcm_decoded[block_position * channels]);
            if (stereo) {
                samples[sample_count][1] = int16_to_float(
                    adpcm_decoded[block_position * channels + 1]);
            }
        } else {
            hwaddr addr;
            if (stream) {
                addr = segment_offset + cbo * block_size;
            } else {
                uint32_t linear_addr = ba + cbo * (uint32_t)block_size;
                addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF,
                                    linear_addr);
            }

            for (unsigned int channel = 0; channel < channels; channel++) {
                uint32_t ival;
                float fval;
                switch (sample_size) {
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
                    ival = ldub_phys(address_space_memory, addr);
                    fval = uint8_to_float((uint8_t)(ival & 0xff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
                    ival = lduw_le_phys(address_space_memory, addr);
                    fval = int16_to_float((int16_t)(ival & 0xffff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int24_to_float(ival);
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int32_to_float(ival);
                    break;
                default:
                    fval = 0.0f;
                    break;
                }
                samples[sample_count][channel] = fval;
                addr += container_size;
            }
        }

        if (!stereo) {
            samples[sample_count][1] = samples[sample_count][0];
        }
    }

    if (cbo > ebo) {
        if (stream) {
            d->vp.ssl[v].ssl_seg += 1;
            cbo = 0;
            if (d->vp.ssl[v].ssl_seg < d->vp.ssl[v].count[ssl_index]) {
                /* Move to next segment */
            } else {
                int next_index = (ssl_index + 1) % 2;
                d->vp.ssl[v].ssl_index = next_index;
                d->vp.ssl[v].ssl_seg = 0;
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
        } else {
            if (loop) {
                cbo = lbo;
            } else {
                cbo = ebo;
                /* SRC can read ahead of its output. Keep the voice active
                 * until its buffered samples have actually reached the mix. */
                d->vp.filters[v].resample_source_ended = true;
            }
        }
    }

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                   NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return sample_count;
}

/* ============================================================
 * Voice resampling (libsamplerate, from xemu)
 *
 * Pitch-shifted voices are resampled through the vendored libsamplerate
 * using the same sinc converter as xemu. The callback pulls source
 * samples from voice_get_samples() as the converter needs them.
 * ============================================================ */

static long voice_resample_callback(void *cb_data, float **data)
{
    MCPXAPUVoiceFilter *filter = cb_data;
    uint16_t v = filter->voice;
    MCPXAPUState *d = container_of(filter, MCPXAPUState, vp.filters[v]);

    int sample_count = 0;
    while (sample_count < NUM_SAMPLES_PER_FRAME && !filter->resample_source_ended) {
        int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                    NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
        if (!active) {
            break;
        }
        int count = voice_get_samples(
            d, v, &filter->resample_buf[sample_count],
            NUM_SAMPLES_PER_FRAME - sample_count);
        if (count <= 0) {
            break;
        }
        sample_count += count;
    }

    if (sample_count < NUM_SAMPLES_PER_FRAME && !filter->resample_source_ended) {
        /* Starvation causes SRC to hang on repeated calls. Provide silence. */
        memset(&filter->resample_buf[sample_count], 0,
               2 * (NUM_SAMPLES_PER_FRAME - sample_count) * sizeof(float));
        sample_count = NUM_SAMPLES_PER_FRAME;
    }

    *data = (float *)filter->resample_buf;
    return sample_count;
}

static int voice_resample(MCPXAPUState *d, uint16_t v, float samples[][2],
                          int requested_num, float rate)
{
    if (out_of_range("voice", v, MCPX_HW_MAX_VOICES)) return -1;
    MCPXAPUVoiceFilter *filter = &d->vp.filters[v];

    if (filter->resampler == NULL) {
        filter->voice = v;
        int err;
        filter->resampler_type = mcpx_apu_resampler_type();
        filter->resampler = src_callback_new(&voice_resample_callback,
                                             filter->resampler_type, 2, &err, filter);
        if (filter->resampler == NULL) {
            fprintf(stderr, "src error: %s\n", src_strerror(err));
            assert(0);
        }
    }

    int count = src_callback_read(filter->resampler, rate, requested_num,
                                  (float *)samples);
    if (count == -1) {
        DPRINTF("resample error\n");
    }
    if (count != requested_num) {
        DPRINTF("resample returned fewer than expected: %d\n", count);
        if (count == 0 && !filter->resample_source_ended) {
            return -1;
        }
    }

    return count;
}

/* ============================================================
 * Voice processing (main per-voice function)
 * ============================================================ */

/* Two things a title does to a sound that is playing used to cut its wave off
 * mid-swing, a tick each time:
 *
 * - A new volume. The registers hold a target (TAR_VOL), and the voice now
 *   gets there over the block.
 * - A stop (or a restart, a pause). Turok Evolution stops a swing or a step to
 *   play the next one, a few times a second in a fight, some at a quarter of
 *   full scale. The level the voice had reached now dies away in a
 *   millisecond or so; its data is not read again, as the title may free it.
 *
 * Whether the hardware's own output softens a stop is not known.
 * RECOMP_APU_VOLUME_RAMP=0 has both at once. */
static bool volume_ramp_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_VOLUME_RAMP");
        on = !e || !*e || atoi(e) != 0;
    }
    return on != 0;
}

#define TAIL_KEEP (1.0f - 1.0f / 64.0f)   /* a sample */

/* The sounds that stopped in earlier blocks, into this one. */
static void voice_tails_play(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    for (int b = 0; b < NUM_MIXBINS; b++) {
        float level = d->vp.tails[b];
        if (level == 0.0f) continue;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) mixbins[b][i] += level *= TAIL_KEEP;
        d->vp.tails[b] = fabsf(level) < 1e-6f ? 0.0f : level;
    }
}

/* A voice that played in the last block and is not carrying on from there. */
static void voice_tail_begin(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], uint16_t v)
{
    MCPXAPUVoiceEnd *end = &d->vp.ends[v];
    if (!end->heard) return;
    end->heard = false;
    if (!volume_ramp_enabled()) return;
    for (int b = 0; b < 9; b++) {
        float level = end->level[b];
        if (level == 0.0f) continue;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) mixbins[end->bin[b]][i] += level *= TAIL_KEEP;
        d->vp.tails[end->bin[b]] += level;
    }
}

/* Once the lists `first` to `last` have been played: the voices last heard in
 * them that were not played this time. Once a block for each list. */
static void voice_tails_begin(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], int first, int last)
{
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        MCPXAPUVoiceEnd *end = &d->vp.ends[v];
        if (end->list < first || end->list > last) continue;
        if (!end->now) voice_tail_begin(d, mixbins, (uint16_t)v);
        end->now = false;
    }
}

static void voice_process(MCPXAPUState *d,
                          float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          float sample_buf[NUM_SAMPLES_PER_FRAME][2],
                          uint16_t v, int voice_list)
{
    if (v >= MCPX_HW_MAX_VOICES) return;
    bool stereo = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    bool paused = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = paused;

    if (paused) return;

    /* Step filter envelope */
    float ef_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
        NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
        NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR);
    if (ef_value < 0.0f) ef_value = 0.0f;
    if (ef_value > 1.0f) ef_value = 1.0f;

    int16_t p = (int16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                         NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    int8_t ps = (int8_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_ENV0,
                                        NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE);
    float rate = 1.0f / powf(2.0f, (p + ps * 32 * ef_value) / 4096.0f);
    dbg->rate = rate;

    /* Step amplitude envelope */
    float ea_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    if (ea_value < 0.0f) ea_value = 0.0f;
    if (ea_value > 1.0f) ea_value = 1.0f;

    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));

    bool multipass = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS) != 0;
    dbg->multipass = multipass;
    bool finished = false;

    if (multipass) {
        /* Read from multipass bin */
        int mp_bin = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        dbg->multipass_bin = (uint8_t)mp_bin;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            samples[i][0] = mixbins[mp_bin][i];
            samples[i][1] = mixbins[mp_bin][i];
        }
        bool clear_mix = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX) != 0;
        if (clear_mix) {
            memset(&mixbins[mp_bin][0], 0, sizeof(mixbins[0]));
        }
    } else {
        int empty = 0;
        for (int sample_count = 0; sample_count < NUM_SAMPLES_PER_FRAME;) {
            int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            if (!active) return;
            int count = voice_resample(d, v, &samples[sample_count],
                                       NUM_SAMPLES_PER_FRAME - sample_count, rate);
            if (count < 0) break;
            /* An active voice that keeps producing nothing is an underrun,
             * not a reason to spin. Asking it again at once cannot change the
             * answer, and this loop holds d->lock: Burnout 3's vehicle select
             * sat here indefinitely while the title waited in voice_lock. */
            if (count == 0 && ++empty > 4) break;
            sample_count += count;
            if (d->vp.filters[v].resample_source_ended && sample_count < NUM_SAMPLES_PER_FRAME) {
                finished = true;
                break;
            }
        }
    }

    int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    if (!active) return;

    /* Get volume bins */
    int bin[8];
    bin[0] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
    bin[1] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
    bin[2] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
    bin[3] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    bin[4] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
    }

    uint16_t vol[8];
    vol[0] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    vol[1] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    vol[2] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
    vol[3] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    vol[4] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    vol[5] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);
    vol[6] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8);
    vol[6] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4);
    vol[6] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0);
    vol[7] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8);
    vol[7] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4);
    vol[7] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0);

    for (int i = 0; i < 8; i++) {
        dbg->bin[i] = (uint8_t)bin[i];
        dbg->vol[i] = vol[i];
    }

    if (voice_should_mute(v)) {
        if (finished) voice_off(d, v);
        return;
    }

    /* Low-pass filter */
    int fmode = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC,
                               NV_PAVS_VOICE_CFG_MISC_FMODE);
    bool lpf = false;
    if (v < MCPX_HW_MAX_3D_VOICES) {
        lpf = (fmode == 1);
    } else {
        lpf = stereo ? (fmode == 1) : (fmode & 1) != 0;
    }
    if (lpf) {
        for (int ch = 0; ch < 2; ch++) {
            int16_t fc = (int16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC0);
            float fc_f = clampf(powf(2, fc / 4096.0f), 0.003906f, 1.0f);
            uint16_t q = (uint16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC1);
            float q_f = clampf(q / (1.0f * 0x8000), 0.079407f, 1.0f);
            sv_filter *filter = &d->vp.filters[v].svf[ch];
            setup_svf(filter, fc_f, q_f, F_LP);
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                samples[i][ch] = run_svf(filter, samples[i][ch]);
                samples[i][ch] = fminf(fmaxf(samples[i][ch], -1.0f), 1.0f);
            }
        }
    }

    /* From the centre (mcpx_apu_mark_voices): the sound as it is before it is
     * placed, in the centre's bin, as loud as all the bins it leaves. */
    const bool centred = channels == 1 && voice_marked(v);
    float plain[NUM_SAMPLES_PER_FRAME];
    if (centred || d->vp.filters[v].gain[8] != 0.0f)
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) plain[i] = samples[i][0];

    /* HRTF processing for 3D voices: one sound in, an ear's each out */
    bool placed = false;
    if (v < MCPX_HW_MAX_3D_VOICES && apu_hrtf_enabled()) {
        uint16_t hrtf_handle =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                                     NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
        if (hrtf_handle != HRTF_NULL_HANDLE) {
            hrtf_filter_process(&d->vp.filters[v].hrtf, samples, samples);
            placed = true;
        }
    }

    /* Mix into bins */
    float trace_peak = 0.0f;
    bool tracing = voice_trace_pending[v];
    MCPXAPUVoiceFilter *state = &d->vp.filters[v];
    MCPXAPUVoiceEnd *end = &d->vp.ends[v];
    if (!state->gain_set) voice_tail_begin(d, mixbins, v);   /* restarted while it played */
    float centre = 0.0f, ear[2] = {1.0f, 1.0f};
    if (centred && placed)         /* what its filters make of it, by power */
        for (int e = 0; e < 2; e++) {
            const float *c = state->hrtf.ch[e].hrir_coeff_cur;
            ear[e] = 0.0f;
            for (int k = 0; k < HRTF_NUM_TAPS; k++) ear[e] += c[k] * c[k];
        }
    for (int b = 0; b < 8; b++) {
        float g = ea_value;
        float hr;
        if ((v < MCPX_HW_MAX_3D_VOICES) && (b < 4)) {
            hr = (float)(1 << d->vp.hrtf_headroom);
        } else {
            hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
        }
        g *= attenuate(vol[b]) / hr;
        if (centred && (bin[b] < 2 || (bin[b] > 3 && bin[b] < 10))) {   /* a speaker's, or its submix's */
            centre += g * g * ear[b < 4 && b > 1];
            g = 0.0f;
        }
        /* A placed voice's first four volumes go to the submixes DirectSound
         * sets as front left, back left, front right, back right (6 8 7 9):
         * two for the left ear, two for the right. All four used to get the
         * left one, as the voice is mono, and every 3D sound came from the
         * middle. The rest (the reverb's send) take both ears'. */
        float left = b % channels ? 0.0f : 1.0f;
        if (placed && channels == 1) {
            left = b < 2 ? 1.0f : b < 4 ? 0.0f : 0.5f;
        }
        float right = 1.0f - left;
        float from = state->gain_set && volume_ramp_enabled() ? state->gain[b] : g;
        state->gain[b] = g;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            float gain = from + (g - from) * (float)(i + 1) / NUM_SAMPLES_PER_FRAME;
            float out = gain * (left * samples[i][0] + right * samples[i][1]);
            mixbins[bin[b]][i] += out;
            end->level[b] = out;
            if (tracing) trace_peak = fmaxf(trace_peak, fabsf(out));
        }
        end->bin[b] = (uint8_t)bin[b];
    }
    {   /* RECOMP_SOUND_TRACE=1: as native_sound.c tells it, to compare the two */
        static int trace = -1;
        static unsigned blocks[MCPX_HW_MAX_VOICES];
        if (trace < 0) trace = getenv("RECOMP_SOUND_TRACE") != NULL;
        if (!state->gain_set) blocks[v] = 0;
        if (trace && !voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) &&
                !voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_MULTIPASS) && !(blocks[v]++ % 256u)) {
            uint32_t mark = 0, at = voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA);
            int16_t fc = (int16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_FCA, NV_PAVS_VOICE_TAR_FCA_FC0);
            uint16_t q = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_FCA, NV_PAVS_VOICE_TAR_FCA_FC1);
            float ears[2] = {0};
            for (int i = 0; i < 64; i++)
                mark = mark * 31u + *(const uint8_t *)mcpx_apu_ram_address(
                    get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, at + i), 1);
            for (int e = 0; e < 2; e++)
                for (int k = 0; k < HRTF_NUM_TAPS; k++) ears[e] += state->hrtf.ch[e].hrir_coeff_tar[k] * state->hrtf.ch[e].hrir_coeff_tar[k];
            fprintf(stderr, "[MIX] v%d data %08X rate %.4f low %.4f/%.3f taps %.4f %.4f delay %.0f bins %d %d %d %d %d %d %d %d "
                    "gain %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n",
                    v, mark, rate, lpf ? clampf(powf(2, fc / 4096.0f), 0.003906f, 1.0f) : 1.0f,
                    lpf ? clampf(q / 32768.0f, 0.079407f, 1.0f) : 0.0f,
                    placed ? sqrtf(ears[0]) : 0.0f, placed ? sqrtf(ears[1]) : 0.0f, placed ? state->hrtf.itd_tar : 0.0f,
                    bin[0], bin[1], bin[2], bin[3], bin[4], bin[5], bin[6], bin[7], state->gain[0], state->gain[1],
                    state->gain[2], state->gain[3], state->gain[4], state->gain[5], state->gain[6], state->gain[7]);
        }
    }
    end->level[8] = 0.0f;
    end->bin[8] = 2;
    if (centred || (state->gain_set && state->gain[8] != 0.0f)) {
        float g = fminf(sqrtf(centre), 1.0f);
        float from = state->gain_set && volume_ramp_enabled() ? state->gain[8] : g;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            mixbins[2][i] += end->level[8] = (from + (g - from) * (float)(i + 1) / NUM_SAMPLES_PER_FRAME) * plain[i];
        state->gain[8] = g;
    } else state->gain[8] = 0.0f;
    state->gain_set = true;
    end->heard = end->now = true;
    end->list = (uint8_t)voice_list;
    if (voice_trace_pending[v] && trace_peak > 0.0f) {
        trace_voice_event(d, v, "mixed");
        voice_trace_pending[v] = false;
    }

    /* VP monitor mix */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        float g = 0.0f;
        for (int b = 0; b < 8; b++) {
            float hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
            float bg = attenuate(vol[b]) / hr;
            if (bg > g) g = bg;
        }
        g *= ea_value;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            sample_buf[i][0] += g * samples[i][0];
            sample_buf[i][1] += g * samples[i][1];
        }
    }

    if (finished) voice_off(d, v);
    (void)voice_list;
}

/* ============================================================
 * Voices the title is changing
 * ============================================================ */

/* The title locks a voice for the few register writes that move it or set its
 * volume, and a frame can come round to it just then. Such a voice used to be
 * left out of that frame: 0.7 ms of silence in a sound that was playing, a
 * click out and a click back in, several times a second while the player
 * walked (issue #51). The mixer waits for the lock instead, as the hardware
 * does. The wait is short of a frame and shared by all the voices of one: a
 * title thread that is descheduled with the lock, or that itself waits for
 * d->lock, costs its voice that one block and nothing else.
 * RECOMP_APU_LOCK_WAIT=<microseconds> sets it (0: leave locked voices out). */
#define VOICE_LOCK_WAIT_US 500

typedef struct VoiceLockWait {
    LONGLONG deadline;             /* 0 until a voice of this frame had to be waited for */
    unsigned waited, missed;
} VoiceLockWait;

/* True with v's guard held and the voice unlocked; false, without the guard,
 * when the title still holds the lock at the end of the frame's wait. */
static bool voice_guard_unlocked(MCPXAPUState *d, uint16_t v, VoiceLockWait *wait)
{
    static LONGLONG allowance = -1, frequency;
    LARGE_INTEGER now;

    qemu_mutex_lock(&d->vp.voice_guard[v]);
    if (!is_voice_locked(d, v)) return true;
    qemu_mutex_unlock(&d->vp.voice_guard[v]);

    wait->waited++;
    if (allowance < 0) {
        const char *e = getenv("RECOMP_APU_LOCK_WAIT");
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        frequency = f.QuadPart;
        allowance = (e && *e ? (LONGLONG)atoi(e) : VOICE_LOCK_WAIT_US) * frequency / 1000000;
        if (allowance < 0) allowance = 0;
    }
    QueryPerformanceCounter(&now);
    if (!wait->deadline) wait->deadline = now.QuadPart + allowance;
    while (now.QuadPart < wait->deadline) {
        for (int i = 0; i < 16; i++) YieldProcessor();
        SwitchToThread();
        qemu_mutex_lock(&d->vp.voice_guard[v]);
        if (!is_voice_locked(d, v)) return true;
        qemu_mutex_unlock(&d->vp.voice_guard[v]);
        QueryPerformanceCounter(&now);
    }
    wait->missed++;
    return false;
}

/* Plays the voices the walk found locked, once the title has let go of them.
 * One it stopped meanwhile is no longer active. */
static void voice_process_waiting(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                                  const uint16_t *voices, const uint8_t *lists, int count, VoiceLockWait *wait)
{
    for (int i = 0; i < count; i++) {
        uint16_t v = voices[i];
        if (!voice_guard_unlocked(d, v, wait)) continue;
        if (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE))
            voice_process(d, mixbins, d->vp.sample_buf, v, lists[i]);
        qemu_mutex_unlock(&d->vp.voice_guard[v]);
    }
}

/* RECOMP_APU_DIAG: how often that happened, once a second. */
static void voice_lock_wait_report(const VoiceLockWait *wait)
{
    static int diag = -1;
    static unsigned waited, missed;
    static DWORD last;
    if (diag < 0) diag = getenv("RECOMP_APU_DIAG") != NULL;
    if (!diag) return;
    waited += wait->waited;
    missed += wait->missed;
    if (GetTickCount() - last < 1000) return;
    last = GetTickCount();
    if (waited) fprintf(stderr, "[APU-LOCK] last second: %u voice blocks waited for the title, %u left out\n", waited, missed);
    waited = missed = 0;
}

/* ============================================================
 * VP Frame - Process all voice lists
 *
 * Simplified single-threaded version (no worker threads initially)
 * ============================================================ */

static uint32_t idle_reported[MCPX_HW_MAX_VOICES], idle_serial;   /* when each was last reported idle */

/* The front end's trap for a voice found idle, checked under its guard. */
static bool voice_report_idle(MCPXAPUState *d, uint16_t v)
{
    bool report = false;
    if ((d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE) == NV_PAPU_FECTL_FEMETHMODE_TRAPPED) return false;
    qemu_mutex_lock(&d->vp.voice_guard[v]);
    if (!is_voice_locked(d, v) &&
        !voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE)) {
        idle_reported[v] = ++idle_serial;
        qatomic_and(&g_stopped[v / 32], ~(1u << (v % 32)));
        fe_method(d, SE2FE_IDLE_VOICE, v);
        report = true;
    }
    qemu_mutex_unlock(&d->vp.voice_guard[v]);
    return report;
}

/* Between frames: a voice the title has just stopped, reported idle.
 *
 * DirectSound's Stop spins until the voice is reported (sub_001B404B in Turok
 * Evolution, reading the clock). The hardware walks its lists every 0.67 ms,
 * so that is short; the frames here are made eight at a time, every 5.3 ms,
 * and each sound stopped held the game up for as much -- two or three in one
 * of its frames made a hitch of 10 to 15 ms, several a second.
 *
 * True with a trap raised; the caller delivers the interrupt and asks again. */
bool mcpx_apu_vp_report_stopped(MCPXAPUState *d)
{
    uint32_t any = 0;
    for (int i = 0; i < MCPX_HW_MAX_VOICES / 32; i++) any |= (uint32_t)g_stopped[i];
    if (!any) return false;
    for (int list = 0; list < 3; list++) {
        uint32_t v = d->regs[voice_list_regs[list].top];
        for (int i = 0; i < MCPX_HW_MAX_VOICES && v < MCPX_HW_MAX_VOICES; i++) {
            if (voice_stopped((uint16_t)v) && voice_report_idle(d, (uint16_t)v)) return true;
            v = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
        }
    }
    return false;
}

void mcpx_apu_vp_frame(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    int idle_pick = -1;
    uint16_t waiting[MCPX_HW_MAX_VOICES];     /* active, but locked as the walk came by */
    uint8_t waiting_list[MCPX_HW_MAX_VOICES];
    int waiting_count = 0;
    VoiceLockWait wait = {0};

    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
    voice_tails_play(d, mixbins);

    for (int list = 0; list < 3; list++) {
        hwaddr top, current, next;
        top = voice_list_regs[list].top;
        current = voice_list_regs[list].current;
        next = voice_list_regs[list].next;

        /* The last list's voices (multipass) play what the others mixed, so
         * those have to be in by now. */
        if (list == 2) {
            voice_process_waiting(d, mixbins, waiting, waiting_list, waiting_count, &wait);
            waiting_count = 0;
            voice_tails_begin(d, mixbins, 0, 1);
        }

        d->regs[current] = d->regs[top];

        for (int i = 0; d->regs[current] != 0xFFFF; i++) {
            if (i >= MCPX_HW_MAX_VOICES) {
                DPRINTF("Voice list contains invalid entry!\n");
                break;
            }

            uint16_t v = (uint16_t)d->regs[current];
            /* DirectSound relinks its lists while this walk runs (it does not
             * take d->lock), so a link read mid-update can name a voice that
             * does not exist. Following it indexed the per-voice tables out of
             * bounds -- a crash in Turok Evolution's flying level. End the list
             * for this frame instead; the next frame walks it whole again. */
            if (v >= MCPX_HW_MAX_VOICES) {
                static unsigned reported;
                if (reported < 16) {
                    reported++;
                    fprintf(stderr, "[APU] voice list %d links to voice %u: list ends here this frame\n",
                            list, v);
                }
                break;
            }
            d->regs[next] = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            /* RECOMP_APU_VOICE_TRACE: each list's voices once a second --
             * format, stream state, position and pitch. */
            {
                static int trace = -1;
                static DWORD next_report;
                static int reporting;
                if (trace < 0) trace = getenv("RECOMP_APU_VOICE_TRACE") != NULL;
                if (trace && list == 0 && i == 0) {
                    reporting = (long)(GetTickCount() - next_report) >= 0;
                    if (reporting) next_report = GetTickCount() + 1000;
                }
                if (trace && reporting) {
                    uint32_t fmt = ldl_le_phys(address_space_memory,
                                               d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE + NV_PAVS_VOICE_CFG_FMT);
                    fprintf(stderr, "[VOICE] list %d v%u act %u paused %u fmt %08X stream %u cbo %u ebo %u ssl %d/%d/%d pitch %d\n",
                            list, v,
                            voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE),
                            voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED),
                            fmt, voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE),
                            voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO),
                            voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO),
                            d->vp.ssl[v].ssl_index, d->vp.ssl[v].ssl_seg, d->vp.ssl[v].count[d->vp.ssl[v].ssl_index],
                            (int16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK, NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH));
                    if (voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) &&
                            d->vp.ssl[v].count[d->vp.ssl[v].ssl_index]) {
                        int index = d->vp.ssl[v].ssl_index;
                        hwaddr entry = d->regs[NV_PAPU_VPSSLADDR] +
                                       (d->vp.ssl[v].base[index] + d->vp.ssl[v].ssl_seg) * 8;
                        uint32_t seg = ldl_le_phys(address_space_memory, entry);
                        uint32_t seglen = ldl_le_phys(address_space_memory, entry + 4);
                        uint32_t cbo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO);
                        const int16_t *pcm = (const int16_t *)mcpx_apu_ram_address(seg, 64);
                        fprintf(stderr, "[VOICE]   v%u segment %08X len %08X (cs %u) at cbo: %d %d %d %d %d %d %d %d\n",
                                v, seg, seglen, (seglen >> 16) & 3, pcm[cbo % 512 * 2], pcm[cbo % 512 * 2 + 1],
                                pcm[2], pcm[3], pcm[100], pcm[101], pcm[500], pcm[501]);
                    }
                    if (!voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE)) {
                        uint32_t ba = voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA);
                        hwaddr data = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, ba);
                        uint32_t first = ldl_le_phys(address_space_memory, data);
                        fprintf(stderr, "[VOICE]   v%u ba %06X data phys %08llX host %p first %08X\n", v, ba,
                                (unsigned long long)data, (void *)mcpx_apu_ram_address(data, 4), first);
                    }
                    {
                        fprintf(stderr, "[VOICE]   v%u vol A %08X B %08X C %08X\n", v,
                                ldl_le_phys(address_space_memory, d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE + NV_PAVS_VOICE_TAR_VOLA),
                                ldl_le_phys(address_space_memory, d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE + NV_PAVS_VOICE_TAR_VOLB),
                                ldl_le_phys(address_space_memory, d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE + NV_PAVS_VOICE_TAR_VOLC));
                        fprintf(stderr, "[VOICE]   v%u bins %u %u %u %u %u %u %u %u\n", v,
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN),
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN),
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN),
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN),
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN),
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN),
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V6BIN),
                                voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V7BIN));
                    }
                    if (v < MCPX_HW_MAX_3D_VOICES) {
                        /* Its place: the title's filter for each ear (gain at
                         * DC and overall) and the delay between them. */
                        unsigned handle = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                                                         NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
                        if (handle < HRTF_ENTRY_COUNT) {
                            float sum[2] = {0}, size[2] = {0}, energy[2] = {0};
                            for (int ear = 0; ear < 2; ear++)
                                for (int k = 0; k < HRTF_NUM_TAPS; k++) {
                                    float c = d->vp.hrtf.entries[handle].hrir[ear][k];
                                    sum[ear] += c; size[ear] += fabsf(c); energy[ear] += c * c;
                                }
                            fprintf(stderr, "[VOICE]   v%u hrtf %u itd %.2f sum %.3f %.3f size %.3f %.3f rms %.3f %.3f submixes %u %u %u %u\n",
                                    v, handle, d->vp.hrtf.entries[handle].itd, sum[0], sum[1], size[0], size[1],
                                    sqrtf(energy[0]), sqrtf(energy[1]), d->vp.hrtf_submix[0], d->vp.hrtf_submix[1],
                                    d->vp.hrtf_submix[2], d->vp.hrtf_submix[3]);
                        }
                    }
                    if (list == 0 && i == 0) {
                        int f;
                        for (f = 0; f < 4; f++)
                            fprintf(stderr, "[VOICE]   GP out fifo %d base %06X end %06X cur %06X\n", f,
                                    d->regs[NV_PAPU_GPOFBASE0 + 0x10 * f], d->regs[NV_PAPU_GPOFEND0 + 0x10 * f],
                                    d->regs[NV_PAPU_GPOFCUR0 + 0x10 * f]);
                        for (f = 0; f < 2; f++)
                            fprintf(stderr, "[VOICE]   EP in fifo %d base %06X end %06X cur %06X; out fifo %d base %06X end %06X cur %06X\n", f,
                                    d->regs[NV_PAPU_EPIFBASE0 + 0x10 * f], d->regs[NV_PAPU_EPIFEND0 + 0x10 * f],
                                    d->regs[NV_PAPU_EPIFCUR0 + 0x10 * f], f,
                                    d->regs[NV_PAPU_EPOFBASE0 + 0x10 * f], d->regs[NV_PAPU_EPOFEND0 + 0x10 * f],
                                    d->regs[NV_PAPU_EPOFCUR0 + 0x10 * f]);
                        fprintf(stderr, "[VOICE]   headroom hrtf %u submix %u %u %u %u %u %u %u %u\n",
                                d->vp.hrtf_headroom, d->vp.submix_headroom[0], d->vp.submix_headroom[1],
                                d->vp.submix_headroom[2], d->vp.submix_headroom[3], d->vp.submix_headroom[4],
                                d->vp.submix_headroom[5], d->vp.submix_headroom[6], d->vp.submix_headroom[7]);
                        fprintf(stderr, "[VOICE]   EPFADDR %08X first page %08X\n", d->regs[NV_PAPU_EPFADDR],
                                ldl_le_phys(address_space_memory, d->regs[NV_PAPU_EPFADDR]));
                        fprintf(stderr, "[VOICE]   GPFADDR %08X first page %08X VPSGEADDR %08X\n",
                                d->regs[NV_PAPU_GPFADDR], ldl_le_phys(address_space_memory, d->regs[NV_PAPU_GPFADDR]),
                                d->regs[NV_PAPU_VPSGEADDR]);
                    }
                }
            }

            /* A voice the title has locked is one it is in the middle of
             * changing, and VOICE_ON is one: it locks the voice, links it in
             * as the list's top and only then sets ACTIVE_VOICE, on the
             * title's thread while this walk runs. Seen in between, a voice
             * being started read as idle, and the ISR retired it -- a playing
             * voice on DirectSound's finished list, freed later while still
             * there. The per-voice guard makes this check and processing
             * indivisible with granting the title's lock. A locked active
             * voice is played after the others (voice_process_waiting), when
             * its data and filters are consistent again. */
            qemu_mutex_lock(&d->vp.voice_guard[v]);
            bool locked_now = is_voice_locked(d, v);
            if (!voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE)) {
                /* Frames each voice has sat idle but locked: a title that
                 * held the lock while waiting for this report would wait for
                 * good, and that should show (once a second is 188 frames). */
                static uint16_t locked_idle_frames[MCPX_HW_MAX_VOICES];
                if (!locked_now) {
                    locked_idle_frames[v] = 0;
                    if (idle_pick < 0 || idle_reported[v] < idle_reported[idle_pick])
                        idle_pick = v;   /* reported after the walk (below) */
                } else if (++locked_idle_frames[v] == 188) {
                    static unsigned reported;
                    if (reported++ < 16)
                        fprintf(stderr, "[APU] voice %u has been idle and locked for a second;"
                                        " its idle report waits for the unlock\n", v);
                }
            } else if (!locked_now) {
                /* Process voice directly (single-threaded) */
                voice_process(d, mixbins, d->vp.sample_buf, v, list);
            } else if (waiting_count < MCPX_HW_MAX_VOICES) {
                waiting[waiting_count] = v;
                waiting_list[waiting_count++] = (uint8_t)list;
            }
            qemu_mutex_unlock(&d->vp.voice_guard[v]);
            d->regs[current] = d->regs[next];
        }
    }

    voice_process_waiting(d, mixbins, waiting, waiting_list, waiting_count, &wait);
    voice_tails_begin(d, mixbins, 2, 2);
    voice_lock_wait_report(&wait);

    /* One idle voice is reported a frame, through the front end's trap: the
     * one reported least recently, checked again under its guard. Hardware
     * stops on each idle voice's trap until the ISR resumes it and then goes
     * on down the list, so every idle voice is reported. Taking the first in
     * the list each frame instead starved the rest behind one DirectSound
     * leaves linked -- a stereo stream's other half, whose report it ignores
     * -- and the title's wait for the voice it stopped (sub_001B404B) ran to
     * its 5 s timeout: Turok Evolution's New Game, after the start press. */
    if (idle_pick >= 0) voice_report_idle(d, (uint16_t)idle_pick);

    /* VP monitor output */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int16_t isamp[NUM_SAMPLES_PER_FRAME * 2];
        src_float_to_short_array((float *)d->vp.sample_buf, isamp,
                                 NUM_SAMPLES_PER_FRAME * 2);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.frame_buf[off + i][0] += isamp[2 * i];
            d->monitor.frame_buf[off + i][1] += isamp[2 * i + 1];
        }
        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    }
}

/* ============================================================
 * VP Init / Finalize / Reset
 * ============================================================ */

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) qemu_mutex_init(&d->vp.voice_guard[v]);
}

void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) qemu_mutex_destroy(&d->vp.voice_guard[v]);
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset(d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    memset(d->vp.ends, 0, sizeof(d->vp.ends));
    memset(d->vp.tails, 0, sizeof(d->vp.tails));
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        hrtf_filter_init(&d->vp.filters[v].hrtf);
    }
}
