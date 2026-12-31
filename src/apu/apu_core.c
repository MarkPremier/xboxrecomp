/*
 * MCPX APU Core - Standalone extraction from xemu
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
#include "apu.h"
#include "apu_xaudio2.h"
#include "fpconv.h"
#include "../kernel/xbox_memory_layout.h"   /* XBOX_WORKER_STACK_TOP */

/* ============================================================
 * Globals
 * ============================================================ */

uint8_t *g_apu_ram_ptr = NULL;

MCPXAPUState *g_state = NULL;

/* Forward declarations for software mixer */
static void mixer_init(void);
static void mixer_render(int16_t frame_buf[][2], int num_samples);
static APUMixerVoice g_mixer_voices[APU_MIXER_MAX_VOICES];
static volatile int g_mixer_active_count = 0;
static CRITICAL_SECTION g_mixer_cs;
static bool g_mixer_initialized = false;
struct McpxApuDebug g_dbg;
struct McpxApuDebug g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4] = { 0 };

/* Global audio mute — disables all AWD/mixer sound playback */
volatile int g_audio_muted = 0;  /* 0 = audio enabled */

/* ============================================================
 * Debug frame markers (minimal stubs)
 * ============================================================ */

void mcpx_debug_begin_frame(void) {}
void mcpx_debug_end_frame(void) {}

/* ============================================================
 * IRQ handling (stubbed - no PCI bus in standalone)
 * ============================================================ */

/* Physical addresses, resolved the way every other bus master here does it
 * (dma_resolve in nv2a_pb_exec.c, bus_resolve in usb/ohci.c).
 *
 * DirectSound builds its voice, SGE and notifier structures in
 * MmAllocateContiguousMemory and hands the APU their physical addresses.
 * Physical P and the contiguous window's 0x80000000 + P are the same bytes on
 * hardware; here the window is separate storage. Reading every address as low
 * RAM meant the voice processor walked zeroes and wrote each "voice done"
 * notification into ordinary RAM, where DirectSound never looked -- so a
 * buffer never reported that it had stopped, and Burnout 3's frontend waits
 * on exactly that (IDirectSoundBuffer::GetStatus, polled forever). */
extern uint32_t g_xbox_image_lo, g_xbox_image_hi;
extern uint32_t xbox_ContiguousAllocatedBytes(void);
extern size_t g_xbox_total_ram, g_xbox_map_size;

uint8_t *mcpx_apu_phys(uint64_t addr)
{
    return mcpx_apu_ram_address(addr, 1);
}

uint8_t *mcpx_apu_ram_address(uint64_t addr, uint32_t bytes)
{
    if (g_state && g_state->physical_mapper) {
        uint8_t *pointer = g_state->physical_mapper(addr, bytes);
        if (pointer)
            return pointer;
        /* An address the mapper cannot place costs that access, not the
         * game: reads see silence, writes go nowhere. (It used to abort,
         * which took the whole program down for one bad audio fetch.) */
        static uint8_t junk[65536];
        static unsigned reported;
        if (reported < 16) {
            reported++;
            fprintf(stderr, "[APU] unmapped DMA address 0x%llX + %u: silence\n",
                    (unsigned long long)addr, bytes);
        }
        if (bytes > sizeof junk) {
            fprintf(stderr, "[APU] unmapped DMA extent too large to stand in for\n");
            abort();
        }
        memset(junk, 0, bytes);
        return junk;
    }
    uint32_t a = (uint32_t)addr & 0x0FFFFFFFu;
    size_t mapped = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;
    if (a >= g_xbox_image_lo && a < g_xbox_image_hi)
        return g_apu_ram_ptr + a;
    if (a < xbox_ContiguousAllocatedBytes())
        return g_apu_ram_ptr + 0x80000000u + a;
    /* Heap RAM can sit above 64 MB (RECOMP_HEAP_BASE): no retail wrap there. */
    if (a < mapped)
        return g_apu_ram_ptr + a;
    return g_apu_ram_ptr + (a & 0x03FFFFFFu);
}

/* DirectSound's own structures -- the voice array (VPVADDR), the SGE and SSL
 * tables, the notifiers, the front end's semaphore -- are contiguous
 * allocations, written by the title through the contiguous window. The
 * kernel tags each physical page with its latest translation (last writer
 * wins), and Turok keeps that rule for the voice processor
 * (RECOMP_APU_NO_REDIR: its music buffers are ordinary RAM sharing page
 * numbers with contiguous blocks). So an ordinary page given the number of the
 * voice array's would have the voice processor read that RAM as voices and
 * write its envelopes and offsets into it. A flying-level soak showed that
 * pattern after nine clean level restarts -- every voice suddenly garbage
 * (links to voice 20866, 29-channel ADPCM), then the game crashing in its
 * heap -- though not yet caught in the act (RECOMP_APU_DS_TRACE reports it).
 * These structures resolve as the DSPs' scratch does: a live contiguous block
 * owning the page wins. Sample data keeps the mapper. */
extern uint8_t *xbox_ApuScratchPointer(uint64_t physical, uint32_t bytes);

uint8_t *mcpx_apu_ds_address(uint64_t addr, uint32_t bytes)
{
    uint8_t *pointer = g_state && g_state->physical_mapper ? xbox_ApuScratchPointer(addr, bytes) : NULL;
    static int trace = -1;   /* RECOMP_APU_DS_TRACE: when the two would differ */
    if (trace < 0) trace = getenv("RECOMP_APU_DS_TRACE") != NULL;
    if (trace && pointer && pointer != g_state->physical_mapper(addr, bytes)) {
        static uint32_t last_page = ~0u;
        static unsigned int reported;
        if ((uint32_t)(addr >> 12) != last_page && reported < 64) {
            last_page = (uint32_t)(addr >> 12);
            reported++;
            fprintf(stderr, "[APU-DS] page 0x%llX: an ordinary retag, kept on its contiguous block\n",
                    (unsigned long long)addr & ~0xFFFull);
        }
    }
    return pointer ? pointer : mcpx_apu_ram_address(addr, bytes);
}

/* `bytes` from physical `addr`, a page at a time: consecutive physical pages
 * need not be stored together here (see xbox_DmaPhysicalPointer), so an
 * extent across a page boundary is looked up page by page. */
void mcpx_apu_ram_copy(uint64_t addr, void *destination, uint32_t bytes)
{
    uint8_t *out = (uint8_t *)destination;
    while (bytes) {
        uint32_t chunk = 4096u - (uint32_t)(addr & 4095u);
        if (chunk > bytes) chunk = bytes;
        memcpy(out, mcpx_apu_ram_address(addr, chunk), chunk);
        out += chunk;
        addr += chunk;
        bytes -= chunk;
    }
}

/* The interrupt line, as the frame thread sees it. update_irq used to call
 * pci_irq_assert, which is an empty stub here, so DirectSound's service
 * routine never ran and no voice completion ever reached it. */
static volatile LONG s_irq_line;

/* xbox_SoundCreate (native_sound.h): the title's function for what the voices
 * have to tell. With it there is no chip here, only its output. */
static void (*s_service)(void);

/* The title is to be interrupted. */
static bool irq_waiting(void)
{
    return s_service ? xbox_sound_waiting() != 0 : InterlockedCompareExchange(&s_irq_line, 0, 0) != 0;
}

static void update_irq(MCPXAPUState *d)
{
    if (d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    }
    if ((d->regs[NV_PAPU_IEN] & NV_PAPU_ISTS_GINTSTS) &&
        ((d->regs[NV_PAPU_ISTS] & ~NV_PAPU_ISTS_GINTSTS) &
         d->regs[NV_PAPU_IEN])) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_GINTSTS);
        InterlockedExchange(&s_irq_line, 1);
    } else {
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~NV_PAPU_ISTS_GINTSTS);
        InterlockedExchange(&s_irq_line, 0);
    }
}

/* ---- delivering it ---------------------------------------------------- */

/* HalGetInterruptVector(5) -- the APU's IRQ -- is what DirectSound connects
 * its service routine to (0x002F8E81 in Burnout 3). */
#define APU_VECTOR 5

typedef void (*apu_guest_fn)(void);
extern apu_guest_fn recomp_lookup(uint32_t xbox_va);
extern int  xbox_worker_stack_alloc(void);
extern void xbox_worker_stack_free(int slot);
extern uint32_t xbox_GetConnectedInterrupt(uint32_t vector);
extern uint32_t xbox_AllocThreadTib(void);
extern int xbox_IrqlBlocksInterrupts(void);
extern int xbox_IrqlGuestCrossings(void);
extern int xbox_AsyncGateEnter(int force);
extern void xbox_AsyncGateLeave(void);
extern int xbox_InterruptLockTry(void);
extern void xbox_InterruptLockLeave(void);
extern int xbox_IrqlEnterInterrupt(int level);
extern void xbox_IrqlLeaveInterrupt(int saved);
#if defined(_MSC_VER)
#  define APU_TLS __declspec(thread)
#else
#  define APU_TLS __thread
#endif
extern APU_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
extern APU_TLS uint32_t g_fs_base;

/* Call the connected service routine while the line is up, from the frame
 * thread, the way the OHCI model delivers USB interrupts (ohci_call_isr):
 * a worker stack for the call, a TIB of this thread's own, and a hold-off
 * while a guest thread sits at raised IRQL, which is when the single-CPU
 * console could not have taken the interrupt. The routine acknowledges by
 * writing ISTS, which drops the line through update_irq. A title served by
 * native_sound.c has its function called in the same way. */
static void apu_deliver_irq(MCPXAPUState *d)
{
    static int tib_ready;
    static int64_t held_since;   /* by a raised IRQL; 0: it is not */
    static unsigned forced;
    static int held_transitions;
    uint32_t kint = 0, routine = 0, context = 0;
    uint8_t *guest_ram = (uint8_t *)(uintptr_t)xbox_GetMemoryOffset();
    apu_guest_fn fn = s_service;
    int slot, force = 0;

    if (!irq_waiting())
        return;
    if (xbox_IrqlBlocksInterrupts()) {
        /* A raise that never lowers must not silence audio, but threads that
         * keep raising and lowering are making progress: delivering past
         * them puts the ISR inside DirectSound's DISPATCH_LEVEL list edits,
         * which one CPU never allows. Only a hold-off with no IRQL change at
         * all is a stuck raise. */
        int64_t now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        int transitions = xbox_IrqlGuestCrossings();
        if (!held_since || transitions != held_transitions) {
            held_transitions = transitions;
            held_since = now;
        }
        if (now - held_since < 33000)   /* 50 frames */
            return;
        force = 1;
        if (++forced <= 5 || !(forced & 1023u))
            fprintf(stderr, "[APU] interrupt forced past a stuck raised IRQL (%u times)\n", forced);
    }
    held_since = 0;
    if (!fn) {
        kint = xbox_GetConnectedInterrupt(APU_VECTOR);
        if (!kint)
            return;
        routine = *(uint32_t *)(guest_ram + kint + 0);
        context = *(uint32_t *)(guest_ram + kint + 4);
        fn = routine ? recomp_lookup(routine) : NULL;
        if (!fn)
            return;
    }
    if (!tib_ready) {
        uint32_t tib = xbox_AllocThreadTib();
        if (!tib)
            return;
        g_fs_base = tib;
        tib_ready = 1;
    }
    slot = xbox_worker_stack_alloc();
    if (slot < 0)
        return;

    qemu_mutex_unlock(&d->lock);
    /* The check above can race a guest raising IRQL; the gate cannot (see
     * xbox_AsyncGateEnter). DirectSound's voice-list counter depends on it. */
    if (!xbox_AsyncGateEnter(force)) {
        xbox_worker_stack_free(slot);
        qemu_mutex_lock(&d->lock);
        return;
    }
    if (!xbox_GuestAudioGuardTryEnter()) {
        xbox_AsyncGateLeave();
        xbox_worker_stack_free(slot);
        qemu_mutex_lock(&d->lock);
        return;
    }
    /* A KeSynchronizeExecution routine is running: on the console the line
     * is masked until it returns, so the ISR waits for the next frame. */
    if (!xbox_InterruptLockTry()) {
        static unsigned waits;
        if (!(waits++ & (waits < 10000 ? 1023u : 65535u)))
            fprintf(stderr, "[APU] interrupt waited for KeSynchronizeExecution (%u times)\n", waits);
        xbox_GuestAudioGuardLeave();
        xbox_AsyncGateLeave();
        xbox_worker_stack_free(slot);
        qemu_mutex_lock(&d->lock);
        return;
    }
    g_esp = XBOX_WORKER_STACK_TOP(slot);
    g_eax = g_ecx = g_edx = g_ebx = g_esi = g_edi = 0;
    g_esp -= 4; *(uint32_t *)(guest_ram + g_esp) = context;
    g_esp -= 4; *(uint32_t *)(guest_ram + g_esp) = kint;
    g_esp -= 4; *(uint32_t *)(guest_ram + g_esp) = 0xDEADBEEFu;
    { int _irql = xbox_IrqlEnterInterrupt(16); fn(); xbox_IrqlLeaveInterrupt(_irql); }
    xbox_InterruptLockLeave();
    xbox_GuestAudioGuardLeave();
    xbox_AsyncGateLeave();
    xbox_worker_stack_free(slot);
    qemu_mutex_lock(&d->lock);

    {
        static unsigned n;
        if (!s_service && n++ < 3) {
            fprintf(stderr, "[APU] interrupt delivered to 0x%08X -> %s\n",
                    routine, (g_eax & 1) ? "claimed" : "declined");
            fflush(stderr);
        }
    }
}

/* ============================================================
 * MMIO Read / Write
 * ============================================================ */

uint64_t mcpx_apu_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    uint64_t r = 0;

    switch (addr) {
    case NV_PAPU_XGSCNT:
        r = (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 100);
        break;
    default:
        if (addr < 0x20000) {
            r = qatomic_read(&d->regs[addr]);
        }
        break;
    }

    /* Uncomment for register tracing:
     * fprintf(stderr, "[APU] read  [0x%05llX] size=%u -> 0x%08llX\n",
     *         (unsigned long long)addr, size, (unsigned long long)r);
     */
    (void)size;
    return r;
}

void mcpx_apu_write(void *opaque, hwaddr addr, uint64_t val,
                     unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;

    /* Uncomment for register tracing:
     * fprintf(stderr, "[APU] write [0x%05llX] size=%u <- 0x%08llX\n",
     *         (unsigned long long)addr, size, (unsigned long long)val);
     */
    (void)size;

    switch (addr) {
    case NV_PAPU_ISTS:
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~(uint32_t)val);
        update_irq(d);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FECTL:
    case NV_PAPU_SECTL:
        qatomic_set(&d->regs[addr], (uint32_t)val);
        /* Starting the APU has to start the frame thread.
         *
         * The thread idles on pause_requested, which init sets and only the
         * test tone ever cleared -- so a title that enabled the APU through
         * these registers got an APU that stayed asleep. Nothing then advanced
         * the front end, and a title waiting on a notify completion (the
         * FEMEMDATA magic write, which is how completion reaches guest memory)
         * waited forever. Wreckless hangs exactly there during DirectSound
         * init, and because it initialises its whole engine behind a
         * successful DirectSound create, that hang is not confined to audio.
         *
         * Resume whenever the write is not switching the block off; the thread
         * re-checks FECTL itself and idles again if it is halted or trapped. */
        {
            uint32_t sectl = qatomic_read(&d->regs[NV_PAPU_SECTL]);
            uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
            bool running =
                ((sectl & NV_PAPU_SECTL_XCNTMODE) != NV_PAPU_SECTL_XCNTMODE_OFF)
                && ((fectl & NV_PAPU_FECTL_FEMETHMODE)
                    != NV_PAPU_FECTL_FEMETHMODE_HALTED);
            if (running && d->pause_requested) {
                d->pause_requested = false;
                fprintf(stderr, "[APU] started by the title"
                                " (SECTL=%08X FECTL=%08X)\n", sectl, fectl);
            }
        }
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FEMEMDATA:
        /* 'magic write' - value written to FEMEMADDR on notify completion */
        ds_stl(d->regs[NV_PAPU_FEMEMADDR], (uint32_t)val);
        qatomic_set(&d->regs[addr], (uint32_t)val);
        break;
    case NV_PAPU_GPSADDR:
    case NV_PAPU_EPSADDR:
    case NV_PAPU_GPFADDR:
    case NV_PAPU_EPFADDR: {
        unsigned slot = addr == NV_PAPU_GPSADDR ? 0 : addr == NV_PAPU_EPSADDR ? 1 :
                        addr == NV_PAPU_GPFADDR ? 2 : 3;
        qatomic_set(&d->regs[addr], (uint32_t)val);
        qatomic_fetch_add(&d->dsp_dma_epoch[slot], 1);
        break;
    }
    default:
        if (addr < 0x20000) {
            qatomic_set(&d->regs[addr], (uint32_t)val);
        }
        break;
    }
}

/* ============================================================
 * Test tone state (used by monitor and test tone functions)
 * ============================================================ */

static struct {
    bool active;
    double phase;
    double phase_inc;
    int16_t amplitude;
} g_test_tone = { false, 0.0, 0.0, 0 };

/* ============================================================
 * Monitor - Audio output (XAudio2 primary, waveOut fallback)
 * ============================================================ */

#if defined(_WIN32)
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#endif
/* On Linux, waveOut* are inert stubs from win32_compat.h: the APU's
 * waveOut fallback path stays inactive and never produces audio. */

/* Ring of waveOut buffers for double-buffering */
#define WAVEOUT_NUM_BUFS 4
#define WAVEOUT_BUF_SAMPLES 2048  /* ~42.7ms at 48kHz, matches 8-frame delivery rate */
#define MIXER_FRAME_SAMPLES 256  /* Internal mixing frame size (matches frame_buf) */

typedef struct {
    HWAVEOUT hwo;
    WAVEHDR  hdrs[WAVEOUT_NUM_BUFS];
    int16_t  bufs[WAVEOUT_NUM_BUFS][WAVEOUT_BUF_SAMPLES][2];
    int      next_buf;
    bool     initialized;
    int      frames_written;
} WaveOutState;

static WaveOutState g_waveout = { 0 };

void mcpx_apu_monitor_init(MCPXAPUState *d, Error **errp)
{
    (void)errp;
    d->monitor.stream = NULL;
    d->monitor.queued_bytes_low = 1024;
    d->monitor.queued_bytes_high = 3072;

    /* Try XAudio2 first (lower latency) */
    if (xa2_init()) {
#ifdef _WIN32
        fprintf(stderr, "[APU] Using XAudio2 audio backend\n");
#endif
        return;
    }
#ifndef _WIN32
    return;
#endif
    if (getenv("RECOMP_AUDIO_SILENT")) return;
    fprintf(stderr, "[APU] XAudio2 unavailable, falling back to waveOut\n");

    WAVEFORMATEX wfx = { 0 };
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = 48000;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = wfx.nChannels * wfx.wBitsPerSample / 8;
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    MMRESULT mr = waveOutOpen(&g_waveout.hwo, WAVE_MAPPER, &wfx,
                               0, 0, CALLBACK_NULL);
    if (mr != MMSYSERR_NOERROR) {
        fprintf(stderr, "[APU] waveOutOpen failed (error %u)\n", mr);
        g_waveout.initialized = false;
        return;
    }

    /* Prepare all headers */
    for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
        memset(&g_waveout.hdrs[i], 0, sizeof(WAVEHDR));
        g_waveout.hdrs[i].lpData = (LPSTR)g_waveout.bufs[i];
        g_waveout.hdrs[i].dwBufferLength = WAVEOUT_BUF_SAMPLES * 2 * sizeof(int16_t);
        waveOutPrepareHeader(g_waveout.hwo, &g_waveout.hdrs[i], sizeof(WAVEHDR));
    }

    g_waveout.next_buf = 0;
    g_waveout.initialized = true;
    g_waveout.frames_written = 0;

    fprintf(stderr, "[APU] waveOut audio output initialized (48kHz stereo 16-bit, %d buffers)\n",
            WAVEOUT_NUM_BUFS);
}

void mcpx_apu_monitor_finalize(MCPXAPUState *d)
{
    (void)d;
    if (xa2_is_active()) {
        xa2_shutdown();
        return;
    }
    if (!g_waveout.initialized) return;

    waveOutReset(g_waveout.hwo);
    for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
        waveOutUnprepareHeader(g_waveout.hwo, &g_waveout.hdrs[i], sizeof(WAVEHDR));
    }
    waveOutClose(g_waveout.hwo);
    g_waveout.initialized = false;
    fprintf(stderr, "[APU] waveOut audio output shut down (%d frames written)\n",
            g_waveout.frames_written);
}

/* Optional raw PCM capture for offline analysis (RECOMP_APU_WAV=<base>):
 * <base>.emu.raw = EP/DSP mixdown before the software mixer,
 * <base>.mix.raw = what is actually submitted to the audio backend. */
static FILE *g_wav_emu, *g_wav_mix, *g_wav_6ch;
static int g_wav_init;
extern int mcpx_apu_surround_window(const int16_t (**frames)[6]);

/* The six channels of the window in frame_buf: from the GP, or native_sound.c. */
static int16_t s_native_six[256][6];
static void surround_window(const int16_t (**frames)[6])
{
    if (s_service) *frames = (const int16_t (*)[6])s_native_six;
    else mcpx_apu_surround_window(frames);
}

static void apu_wav_capture(const int16_t (*buf)[2], int n, int mix)
{
    if (!g_wav_init) {
        g_wav_init = 1;
        const char *base = getenv("RECOMP_APU_WAV");
        if (base) {
            char path[512];
            snprintf(path, sizeof(path), "%s.emu.raw", base);
            g_wav_emu = fopen(path, "wb");
            snprintf(path, sizeof(path), "%s.mix.raw", base);
            g_wav_mix = fopen(path, "wb");
            snprintf(path, sizeof(path), "%s.6ch.raw", base);
            g_wav_6ch = fopen(path, "wb");
        }
    }
    FILE *f = mix ? g_wav_mix : g_wav_emu;
    if (f) {
        fwrite(buf, sizeof(int16_t) * 2, n, f);
    }
    if (!mix && g_wav_6ch) {
        const int16_t (*surround)[6];
        surround_window(&surround);
        fwrite(surround, sizeof(int16_t) * 6, n, g_wav_6ch);
    }
}

/* Declick: a sound that is cut off abruptly makes the mix step from a large
 * value straight to 0 (or vice versa), which is heard as a loud click/peak.
 * When a sample jumps farther than any real waveform does in one step, ramps
 * the jump over a few samples instead of reproducing it. State persists across
 * monitor windows so a cut landing on a window boundary is still smoothed. */
#define DECLICK_THRESH 8000
#define DECLICK_RAMP   32
static int g_declick_prev[2];

static void apu_declick(int16_t (*buf)[2], int n)
{
    for (int ch = 0; ch < 2; ch++) {
        int prev = g_declick_prev[ch];
        int i = 0;
        while (i < n) {
            int d = buf[i][ch] - prev;
            if (d > DECLICK_THRESH || d < -DECLICK_THRESH) {
                int end = i + DECLICK_RAMP;
                if (end > n) end = n;
                int target = buf[end - 1][ch];
                int span = end - i;
                for (int j = i; j < end; j++) {
                    buf[j][ch] = (int16_t)(prev +
                        (int)((long)(target - prev) * (j - i + 1) / span));
                }
                prev = buf[end - 1][ch];
                i = end;
            } else {
                prev = buf[i][ch];
                i++;
            }
        }
        g_declick_prev[ch] = prev;
    }
}

void mcpx_apu_monitor_frame(MCPXAPUState *d)
{
    if ((d->ep_frame_div + 1) % 8) {
        return;
    }

    /* XAudio2 path: submit the EP/DSP mixdown already sitting in frame_buf.
     * Do NOT memset it: the GP/EP output for this window was memcpy'd here by
     * ep_sink_samples()/dsp_frame_stub(). Wiping it left only the software
     * mixer audible -- Bink FMV (software buffer) worked while all VP/DSP game
     * audio was silent. Software voices and the test tone are overdubbed. */
    if (xa2_is_active()) {
        int num_samples = MIXER_FRAME_SAMPLES;  /* one EP/DSP window */

        if (g_test_tone.active && !g_audio_muted) {
            for (int i = 0; i < num_samples; i++) {
                int16_t s = (int16_t)(sin(g_test_tone.phase) * g_test_tone.amplitude);
                d->monitor.frame_buf[i][0] = s;
                d->monitor.frame_buf[i][1] = s;
                g_test_tone.phase += g_test_tone.phase_inc;
                if (g_test_tone.phase >= 2.0 * M_PI)
                    g_test_tone.phase -= 2.0 * M_PI;
            }
        }

        apu_wav_capture((const int16_t (*)[2])d->monitor.frame_buf,
                        num_samples, 0);

        if (!g_audio_muted)
            mixer_render(d->monitor.frame_buf, num_samples);

        apu_declick((int16_t (*)[2])d->monitor.frame_buf, num_samples);

        apu_wav_capture((const int16_t (*)[2])d->monitor.frame_buf,
                        num_samples, 1);

        /* 5.1 (xa2_set_output, the console's audio set to Dolby Digital):
         * the title's own six channels, as the GP leaves them for the EP's
         * AC-3 encoder in its scratch rings (mcpx_apu_surround_window, in
         * AC-3's order: left, centre, right, left surround, right surround,
         * LFE), sent on as PCM in the host's order (front left, front right,
         * centre, LFE, back left, back right). The EP itself is not heard:
         * its encoder needs a ROM the emulation lacks and stalls, which left
         * Dolby Digital silent. The software mixer's stereo (FMV) goes to the
         * front pair. */
        if (xa2_channels() == 6) {
            static int16_t surround_out[MIXER_FRAME_SAMPLES][6];
            const int16_t (*rings)[6];
            surround_window(&rings);
            for (int i = 0; i < num_samples; i++) {
                int left = rings[i][0] + d->monitor.frame_buf[i][0], right = rings[i][2] + d->monitor.frame_buf[i][1];
                surround_out[i][0] = (int16_t)(left > 32767 ? 32767 : left < -32768 ? -32768 : left);
                surround_out[i][1] = (int16_t)(right > 32767 ? 32767 : right < -32768 ? -32768 : right);
                surround_out[i][2] = rings[i][1];
                surround_out[i][3] = rings[i][5];
                surround_out[i][4] = rings[i][3];
                surround_out[i][5] = rings[i][4];
            }
            xa2_submit_samples((const int16_t *)surround_out, num_samples);
            return;
        }

        xa2_submit_samples((const int16_t *)d->monitor.frame_buf, num_samples);
        return;
    }

    if (!g_waveout.initialized) return;

    int idx = g_waveout.next_buf;
    WAVEHDR *hdr = &g_waveout.hdrs[idx];

    /* Wait if this buffer is still playing (with timeout) */
    int wait_loops = 0;
    while (!(hdr->dwFlags & WHDR_DONE) && (hdr->dwFlags & WHDR_INQUEUE)) {
        qemu_mutex_unlock(&d->lock);
        Sleep(1);
        qemu_mutex_lock(&d->lock);
        if (++wait_loops > 50) break;
    }

    /* Fill the large waveOut buffer by rendering multiple 256-sample frames */
    int16_t *out = (int16_t *)g_waveout.bufs[idx];
    int remaining = WAVEOUT_BUF_SAMPLES;
    int out_offset = 0;

    while (remaining > 0) {
        int chunk = (remaining < MIXER_FRAME_SAMPLES) ? remaining : MIXER_FRAME_SAMPLES;

        memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));

        /* Test tone (skip if muted) */
        if (g_test_tone.active && !g_audio_muted) {
            for (int i = 0; i < chunk; i++) {
                int16_t s = (int16_t)(sin(g_test_tone.phase) * g_test_tone.amplitude);
                d->monitor.frame_buf[i][0] = s;
                d->monitor.frame_buf[i][1] = s;
                g_test_tone.phase += g_test_tone.phase_inc;
                if (g_test_tone.phase >= 2.0 * M_PI)
                    g_test_tone.phase -= 2.0 * M_PI;
            }
        }

        /* Mix software voices (skip if muted) */
        if (!g_audio_muted)
            mixer_render(d->monitor.frame_buf, chunk);

        /* Copy to waveOut buffer */
        memcpy(out + out_offset * 2, d->monitor.frame_buf, chunk * 2 * sizeof(int16_t));
        out_offset += chunk;
        remaining -= chunk;
    }

    /* Submit to waveOut */
    hdr->dwFlags &= ~WHDR_DONE;
    waveOutWrite(g_waveout.hwo, hdr, sizeof(WAVEHDR));

    g_waveout.next_buf = (idx + 1) % WAVEOUT_NUM_BUFS;
    g_waveout.frames_written++;
}

/* ============================================================
 * Throttle (timing control for frame pacing)
 * ============================================================ */

#if defined(_WIN32)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static HANDLE g_frame_wake;   /* mcpx_apu_wake, for a thread in frame_wait */
#endif

/* The frame thread has something to look at: a pause, a voice stopped. */
void mcpx_apu_wake(MCPXAPUState *d)
{
    qemu_cond_signal(&d->cond);
#if defined(_WIN32)
    if (g_frame_wake) SetEvent(g_frame_wake);
#endif
}

/* The frame thread's wait between frames, d->lock let go meanwhile, over
 * early at a mcpx_apu_wake. By a high-resolution timer: a condition's wait
 * ends on the system's 15.6 ms tick, so waits of 5 ms took 8 to 15 and the
 * frames came in bursts. (timeBeginPeriod would do too, but for the whole
 * process, and that slowed Turok Evolution's intro movie to a few fps.) */
static void frame_wait(MCPXAPUState *d, int64_t us)
{
#if defined(_WIN32)
    static HANDLE timer;
    static bool tried;
    if (!tried) {
        tried = true;
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (timer) g_frame_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    }
    if (timer && g_frame_wake) {
        LARGE_INTEGER due;
        due.QuadPart = -us * 10;
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
            HANDLE either[2] = {timer, g_frame_wake};
            qemu_mutex_unlock(&d->lock);
            WaitForMultipleObjects(2, either, FALSE, (DWORD)(us / 1000 + 20));
            qemu_mutex_lock(&d->lock);
            return;
        }
    }
#endif
    qemu_cond_timedwait(&d->cond, &d->lock, (int)((us + 999) / 1000));
}

static void throttle(MCPXAPUState *d)
{
    if (d->ep_frame_div % 8) {
        return;
    }

    int64_t now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);

    /* Behind schedule, the frames are made at once until it is caught up:
     * a wait that oversleeps (the system timer can be 15 ms coarse) must not
     * cost audio time, or the output runs slower than real time and the
     * queue drains (crackling). Only a stall of more than eight packets
     * starts the schedule afresh. */
    if (d->next_frame_time_us == 0 ||
        now_us - d->next_frame_time_us > 8 * EP_FRAME_US) {
        d->next_frame_time_us = now_us;
    }

    /* And by the output queue. Paced by the clock alone, it held whatever
     * lead the start left -- about four packets, 21 ms -- and with the
     * system timer at its default 15.6 ms a wait could overshoot by three of
     * them; a game running uncapped at 600+ fps, keeping cores busy, made
     * the rest: the queue ran dry and the sound popped and crackled. Below
     * RECOMP_APU_QUEUE packets (8, about 43 ms) the next is made at once;
     * more than four over it, one is held back, which also takes up any
     * drift between this clock and the device's. */
    {
        static int target = -1;
        int queued = xa2_queued();
        if (target < 0) {
            const char *value = getenv("RECOMP_APU_QUEUE");
            target = value && atoi(value) > 0 ? atoi(value) : 8;
            if (target > 12) target = 12;   /* the backend holds 16 */
        }
        if (queued >= 0 && queued < target && d->next_frame_time_us > now_us)
            d->next_frame_time_us = now_us;
        else if (queued > target + 4)
            d->next_frame_time_us += EP_FRAME_US;
    }

    while (!d->pause_requested) {
        /* A voice the title stops meanwhile (which wakes this) is reported at
         * once; it may be waiting for that. */
        while (!s_service && mcpx_apu_vp_report_stopped(d)) {
            update_irq(d);
            d->set_irq = false;
            apu_deliver_irq(d);
        }
        now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        int64_t remaining_us = d->next_frame_time_us - now_us;
        if (remaining_us >= 1000) {
            /* The title was not to be interrupted just then, as a rule for a
             * few microseconds: tried again for a while without a sleep, which
             * takes a millisecond at best. */
            for (int64_t until = now_us + 1000; irq_waiting() &&
                                                qemu_clock_get_us(QEMU_CLOCK_REALTIME) < until;) {
                qemu_mutex_unlock(&d->lock);
                for (int i = 0; i < 64; i++) YieldProcessor();
                qemu_mutex_lock(&d->lock);
                apu_deliver_irq(d);
            }
            if (irq_waiting()) remaining_us = 1000;
            frame_wait(d, remaining_us);
            apu_deliver_irq(d);
        } else {
            break;
        }
    }
    d->next_frame_time_us += EP_FRAME_US;

    d->sleep_acc_us += (int)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) - now_us);
}

/* ============================================================
 * se_frame - Process one audio frame (VP -> GP -> EP pipeline)
 * ============================================================ */

static double g_apu_yield_s;     /* RECOMP_APU_DIAG: time given away to the title */

#if defined(__linux__)
#include <setjmp.h>
#include <signal.h>
#endif
#if defined(_MSC_VER) || defined(__linux__)
/* Containment. The emulated APU walks voice lists, SGE tables and DSP code
 * that the title is rewriting as it goes, with no lock between them (on
 * hardware a half-written value only plays a wrong sample); each crash so
 * far was such a value used as an index or a size. Those found are checked
 * (out_of_range in apu_vp.c, dsp_out_of_range, fifo_empty_range); a fault
 * still raised by the voice processor, the DSPs or a register write costs
 * that frame's or write's sound instead of the game -- none of them takes a
 * lock of its own, so none is left held. The VEH still logs each fault in
 * full before it comes here. After 64 the stage is left off: sound stops,
 * the game goes on (register writes still run, as DirectSound waits on them). */
static volatile LONG g_apu_faults;

#if defined(__linux__)
/* Where a fault on this thread goes on from, while a stage or a write runs. */
static __thread sigjmp_buf *t_apu_recover;

/* From the fault handler (xbox_PosixMmioFault), with a fault no register
 * page explains. The handler must not have the signal blocked (SA_NODEFER):
 * a register write runs inside it, and the mask is left as it is here. */
void xbox_ApuFaultRecover(uintptr_t pc, uintptr_t address)
{
    sigjmp_buf *recover = t_apu_recover;
    if (!recover) return;
    fprintf(stderr, "[APU] fault at %p, address %p\n", (void *)pc, (void *)address);
    t_apu_recover = NULL;
    siglongjmp(*recover, 1);
}
#else
static int apu_fault_filter(unsigned long code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        return EXCEPTION_EXECUTE_HANDLER;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static bool apu_fault_limit(void)
{
    return g_apu_faults >= 64;
}

static void apu_fault_report(const char *where, unsigned long code)
{
    LONG n = InterlockedIncrement(&g_apu_faults);
    fprintf(stderr, "[APU] fault %08lX in %s contained (%ld so far)%s\n", code, where, n,
            n == 64 ? ": audio emulation stopped, the game goes on" : "");
}

#endif

enum { STAGE_VOICES, STAGE_DSP, STAGE_NATIVE };
static const char *const k_stages[] = {"the voice processor", "the DSP frame", "the mixer"};

static void se_stage(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], int stage)
{
#if defined(_MSC_VER)
    unsigned long code = 0;
    if (apu_fault_limit()) return;
    __try {
#elif defined(__linux__)
    sigjmp_buf here, *outer = t_apu_recover;
    if (apu_fault_limit()) return;
    if (sigsetjmp(here, 0)) {
        t_apu_recover = outer;
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
        apu_fault_report(k_stages[stage], SIGSEGV);
        if (stage == STAGE_NATIVE) xbox_sound_faulted();
        return;
    }
    t_apu_recover = &here;
#endif
    if (stage == STAGE_NATIVE) xbox_sound_mix(mixbins);
    else if (stage == STAGE_DSP) mcpx_apu_dsp_frame(d, mixbins);
    else mcpx_apu_vp_frame(d, mixbins);
#if defined(_MSC_VER)
    } __except (apu_fault_filter(code = GetExceptionCode())) {
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
        apu_fault_report(k_stages[stage], code);
        if (stage == STAGE_NATIVE) xbox_sound_faulted();
    }
#elif defined(__linux__)
    t_apu_recover = outer;
#endif
}

static void apu_write_guarded(void (*write)(void *, hwaddr, uint64_t, unsigned int),
                              MCPXAPUState *d, hwaddr addr, uint64_t val, unsigned int size)
{
#if defined(_MSC_VER)
    unsigned long code = 0;
    __try {   /* not skipped past the limit: DirectSound waits on its writes */
        write(d, addr, val, size);
    } __except (apu_fault_filter(code = GetExceptionCode())) {
        apu_fault_report("a register write", code);
    }
#elif defined(__linux__)
    sigjmp_buf here, *outer = t_apu_recover;
    if (sigsetjmp(here, 0)) {
        t_apu_recover = outer;
        apu_fault_report("a register write", SIGSEGV);
        return;
    }
    t_apu_recover = &here;
    write(d, addr, val, size);
    t_apu_recover = outer;
#else
    write(d, addr, val, size);
#endif
}

/* RECOMP_APU_DSP_PROBE=<level>: what the title's DSP program makes of each mix
 * bin. The voices are left out; every 2^15 samples one bin in turn gets a
 * click of that level, from ten seconds after the start. RECOMP_APU_WAV's
 * .6ch.raw then holds each bin's response, for native_sound.c to match. */
static void apu_dsp_probe(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    static float level = -1.0f;
    static unsigned block;
    if (level < 0.0f) {
        const char *setting = getenv("RECOMP_APU_DSP_PROBE");
        level = setting ? (float)atof(setting) : 0.0f;
    }
    if (level <= 0.0f) return;
    memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    if (block >= 15360u && block % 1024u == 0) {
        const unsigned bin = (block / 1024u - 15u) % NUM_MIXBINS;
        mixbins[bin][0] = level;
        fprintf(stderr, "[APU-PROBE] block %u bin %u\n", block, bin);
    }
    block++;
}

static void se_frame(MCPXAPUState *d)
{
    mcpx_apu_update_dsp_preference(d);
    mcpx_debug_begin_frame();
    g_dbg.gp_realtime = d->gp.realtime;
    g_dbg.ep_realtime = d->ep.realtime;

    int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t elapsed_ms = now_ms - d->frame_count_time_ms;
    if (elapsed_ms >= 1000) {
        g_dbg.utilization = 1.0f - d->sleep_acc_us / (elapsed_ms * 1000.0f);
        g_dbg.frames_processed = (int)(d->frame_count * 1000.0 / elapsed_ms + 0.5);
        d->frame_count_time_ms = now_ms;
        d->frame_count = 0;
        d->sleep_acc_us = 0;
    }
    d->frame_count++;

    /* Buffer for all mixbins for this frame */
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    memset(mixbins, 0, sizeof(mixbins));

    {
        /* RECOMP_APU_DIAG: where a second's frames went. */
        static LARGE_INTEGER frequency, report;
        static double vp_s, dsp_s, out_s;
        static int diag = -1;
        LARGE_INTEGER t0, t1, t2, t3;
        if (diag < 0) diag = getenv("RECOMP_APU_DIAG") != NULL;
        if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&t0);
        se_stage(d, mixbins, STAGE_VOICES);
        QueryPerformanceCounter(&t1);
        apu_dsp_probe(mixbins);
        se_stage(d, mixbins, STAGE_DSP);
        QueryPerformanceCounter(&t2);
        mcpx_apu_monitor_frame(d);
        QueryPerformanceCounter(&t3);
        vp_s += (double)(t1.QuadPart - t0.QuadPart) / frequency.QuadPart;
        dsp_s += (double)(t2.QuadPart - t1.QuadPart) / frequency.QuadPart;
        out_s += (double)(t3.QuadPart - t2.QuadPart) / frequency.QuadPart;
        if (diag && t3.QuadPart - report.QuadPart >= frequency.QuadPart) {
            fprintf(stderr, "[APU-TIME] last second: vp %.0f ms dsp %.0f ms output %.0f ms yield %.0f ms\n",
                    vp_s * 1000, dsp_s * 1000, out_s * 1000, g_apu_yield_s * 1000);
            vp_s = dsp_s = out_s = g_apu_yield_s = 0;
            report = t3;
        }
    }

    d->ep_frame_div++;

    mcpx_debug_end_frame();
}

/* The same block from native_sound.c. */
static void native_frame(MCPXAPUState *d)
{
    static LARGE_INTEGER frequency, report;
    static double mix_s, longest_s;
    static int diag = -1;
    LARGE_INTEGER t0, t1;
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const int at = (int)(d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;

    if (diag < 0) diag = getenv("RECOMP_APU_DIAG") != NULL;
    memset(mixbins, 0, sizeof mixbins);
    QueryPerformanceCounter(&t0);
    se_stage(d, mixbins, STAGE_NATIVE);
    apu_dsp_probe(mixbins);
    xbox_sound_output(mixbins, &d->monitor.frame_buf[at], &s_native_six[at]);
    QueryPerformanceCounter(&t1);
    mcpx_apu_monitor_frame(d);
    d->ep_frame_div++;
    if (diag) {      /* RECOMP_APU_DIAG, as in se_frame */
        double s;
        if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
        s = (double)(t1.QuadPart - t0.QuadPart) / frequency.QuadPart;
        mix_s += s;
        if (s > longest_s) longest_s = s;
        if (t1.QuadPart - report.QuadPart >= frequency.QuadPart) {
            fprintf(stderr, "[SOUND-TIME] last second: mix %.1f ms, the longest block %.2f ms\n", mix_s * 1000, longest_s * 1000);
            mix_s = longest_s = 0;
            report = t1;
        }
    }
}

/* ============================================================
 * APU frame thread (background processing)
 * ============================================================ */

static void *mcpx_apu_frame_thread(void *arg)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(arg);
    /* Above the game's threads: a title running uncapped keeps cores busy,
     * and a late packet is a pop. The thread sleeps between packets. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    qemu_mutex_lock(&d->lock);

    while (!qatomic_read(&d->exiting)) {
        if (d->pause_requested && !g_test_tone.active && !g_mixer_active_count) {
            d->is_idle = true;
            qemu_cond_signal(&d->idle_cond);
            qemu_cond_wait(&d->cond, &d->lock);
            d->is_idle = false;
            continue;
        }

        /* Always run the audio output loop — the software mixer and test tone
         * need continuous frame delivery regardless of APU register state.
         * The VP/DSP pipeline (se_frame) only runs when registers allow it. */
        throttle(d);

        if (s_service) {
            native_frame(d);
            apu_deliver_irq(d);
            qemu_mutex_unlock(&d->lock);   /* a software mixer's call may be waiting */
            SwitchToThread();
            qemu_mutex_lock(&d->lock);
            continue;
        }

        /* The doorbell ack stands in for the GP DSP, which on hardware runs
         * whatever the front end is doing. Tying it to se_frame stopped it
         * whenever FECTL was trapped or halted, and DirectSound then waits
         * forever to post its next command: Burnout 3 stalls in
         * sub_002F805E polling the same doorbell it was acked on at init. */
        mcpx_apu_dsp_ack_poll(d);

        int xcntmode = GET_MASK(qatomic_read(&d->regs[NV_PAPU_SECTL]),
                                NV_PAPU_SECTL_XCNTMODE);

        if (xcntmode != NV_PAPU_SECTL_XCNTMODE_OFF) {
            /* Full pipeline: VP voices → DSP → monitor → audio out. This runs
             * even while FECTL is transiently TRAPPED/HALTED (a method is being
             * written): the GP just processes no new commands, and the GP/EP
             * cadence stays in lockstep. Ticking ep_frame_div on those frames
             * WITHOUT running the GP is what let the EP reader overtake the GP
             * writer -- a 48000/256 = 187.5 Hz comb ("modem" buzz). */
            se_frame(d);
        } else {
            /* APU truly disabled (XCNTMODE off): no DSP runs, so it is safe to
             * advance the frame clock here. Emit a silent window so the XAudio2
             * queue never drains -- a drained queue used to stop/re-prefill the
             * source, cutting long samples off and leaving audible gaps. The
             * software mixer / test tone still overdub in monitor_frame. */
            memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));
            mcpx_apu_monitor_frame(d);
            d->ep_frame_div++;
        }

        /* What xemu's frame thread does after each frame: turn a pending
         * notification (set by the voice processor or a trapped method) into
         * the interrupt line. Nothing here ever did, so the line never rose
         * even before there was anything to deliver it to. */
        if (d->set_irq) {
            update_irq(d);
            d->set_irq = false;
        }
        apu_deliver_irq(d);

        /* Let the guest in once per frame.
         *
         * The thread holds d->lock for its whole loop and only drops it inside
         * throttle()'s wait. Once voices really play, processing can run
         * behind real time, throttle never waits, and the lock is never
         * released -- while every VOICE_ON/OFF/RELEASE the title writes needs
         * it (voice_lock). A critical section is not fair, so the title's
         * thread starved there indefinitely: Burnout 3 froze on its vehicle
         * select, blocked in voice_lock at raised IRQL, which in turn held
         * off every USB interrupt. */
        {
            LARGE_INTEGER y0, y1, f;
            QueryPerformanceCounter(&y0);
            qemu_mutex_unlock(&d->lock);
            SwitchToThread();
            qemu_mutex_lock(&d->lock);
            QueryPerformanceCounter(&y1);
            QueryPerformanceFrequency(&f);
            g_apu_yield_s += (double)(y1.QuadPart - y0.QuadPart) / f.QuadPart;
        }
    }

    qemu_mutex_unlock(&d->lock);
    return NULL;
}

/* ============================================================
 * Wait for idle / resume helpers
 * ============================================================ */

static void mcpx_apu_wait_for_idle(MCPXAPUState *d)
{
    d->pause_requested = true;
    mcpx_apu_wake(d);
    while (!d->is_idle) {
        qemu_cond_wait(&d->idle_cond, &d->lock);
    }
}

static void mcpx_apu_resume(MCPXAPUState *d)
{
    d->pause_requested = false;
    qemu_cond_signal(&d->cond);
}

/* ============================================================
 * Reset
 * ============================================================ */

static void mcpx_apu_reset_locked(MCPXAPUState *d)
{
    memset(d->regs, 0, sizeof(d->regs));
    mcpx_apu_vp_reset(d);

    if (d->gp.dsp) {
        memset((void *)d->gp.dsp->core.pram_opcache, 0,
               sizeof(d->gp.dsp->core.pram_opcache));
    }
    if (d->ep.dsp) {
        memset((void *)d->ep.dsp->core.pram_opcache, 0,
               sizeof(d->ep.dsp->core.pram_opcache));
    }
    d->set_irq = false;
}

/* ============================================================
 * Public API: Init / Shutdown
 * ============================================================ */

MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr)
{
    return mcpx_apu_init_standalone_mapped(ram_ptr, NULL);
}

MCPXAPUState *mcpx_apu_init_standalone_mapped(
    uint8_t *ram_ptr, APUPhysicalMemoryMapper mapper)
{
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(MCPXAPUState));
    if (!d) {
        fprintf(stderr, "[APU] Failed to allocate MCPXAPUState\n");
        return NULL;
    }

    g_apu_ram_ptr = ram_ptr;
    g_state = d;
    d->ram_ptr = ram_ptr;
    d->physical_mapper = mapper;

    d->set_irq = false;
    d->exiting = false;
    d->is_idle = false;
    d->pause_requested = true;

    qemu_mutex_init(&d->lock);
    qemu_mutex_lock(&d->lock);
    qemu_cond_init(&d->cond);
    qemu_cond_init(&d->idle_cond);

    if (!s_service) {
        /* Init VP (voice processor) */
        mcpx_apu_vp_init(d);

        /* Init DSP (GP/EP - stubbed) */
        mcpx_apu_dsp_init(d);
    }

    /* Init software mixer for DirectSound bridge */
    mixer_init();

    /* Init monitor (waveOut output) */
    Error *local_err = NULL;
    mcpx_apu_monitor_init(d, &local_err);
    if (local_err) {
        warn_reportf_err(local_err, "mcpx_apu_monitor_init failed: ");
    }

    /* Start background frame thread */
    qemu_thread_create(&d->apu_thread, "mcpx.apu_thread",
                       mcpx_apu_frame_thread, d, QEMU_THREAD_JOINABLE);
    if (s_service) {
        d->pause_requested = false;
        qemu_mutex_unlock(&d->lock);
        fprintf(stderr, "[SOUND] native mixer, %d voices\n", XBOX_SOUND_VOICES);
        return d;
    }
    mcpx_apu_wait_for_idle(d);
    qemu_mutex_unlock(&d->lock);

    fprintf(stderr, "[APU] MCPX APU initialized (standalone)\n");
    fprintf(stderr, "[APU]   RAM pointer: %p\n", (void *)ram_ptr);
    fprintf(stderr, "[APU]   MMIO base: 0xFE800000 (512KB)\n");
    fprintf(stderr, "[APU]   VP: %d max voices, %d samples/frame\n",
            MCPX_HW_MAX_VOICES, NUM_SAMPLES_PER_FRAME);
    return d;
}

MCPXAPUState *xbox_SoundCreate(void (*service)(void))
{
    MCPXAPUState *d;
    xbox_sound_reset();
    s_service = service;
    d = mcpx_apu_init_standalone_mapped((uint8_t *)xbox_GetMemoryBase(), NULL);
    if (!d) s_service = NULL;
    return d;
}

void mcpx_apu_shutdown(MCPXAPUState *d)
{
    if (!d) return;

    fprintf(stderr, "[APU] Shutting down MCPX APU...\n");

    qemu_mutex_lock(&d->lock);
    mcpx_apu_wait_for_idle(d);
    qatomic_set(&d->exiting, true);
    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);

    qemu_thread_join(&d->apu_thread);
    mcpx_apu_dsp_dma_finalize(d);
    if (!s_service) mcpx_apu_vp_finalize(d);
    mcpx_apu_monitor_finalize(d);

    free(d);
    g_state = NULL;
    fprintf(stderr, "[APU] Shutdown complete\n");
}

/* ============================================================
 * VP MMIO handlers (sub-region at +0x20000)
 *
 * These are called when the game writes to the VP PIO registers
 * to configure voices, SSL, etc.
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size);
void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size);

/* Dispatch a VP-region access (offset 0x20000-0x2FFFF from APU base) */
void mcpx_apu_dispatch_mmio(MCPXAPUState *d, hwaddr addr, uint64_t val,
                             unsigned int size, bool is_write)
{
    if (addr >= 0x20000 && addr < 0x30000) {
        /* VP region */
        hwaddr vp_addr = addr - 0x20000;
        if (is_write) {
            apu_write_guarded(mcpx_apu_vp_write, d, vp_addr, val, size);
        }
        /* VP reads handled by caller if needed */
    } else if (addr >= 0x30000 && addr < 0x40000) {
        /* GP region */
        if (is_write) {
            qemu_mutex_lock(&d->lock);
            apu_write_guarded(mcpx_apu_gp_write, d, addr - 0x30000, val, size);
            qemu_mutex_unlock(&d->lock);
        }
    } else if (addr >= 0x50000 && addr < 0x60000) {
        /* EP region */
        if (is_write) {
            qemu_mutex_lock(&d->lock);
            apu_write_guarded(mcpx_apu_ep_write, d, addr - 0x50000, val, size);
            qemu_mutex_unlock(&d->lock);
        }
    } else if (addr < 0x20000) {
        /* Main APU registers */
        if (is_write) {
            apu_write_guarded(mcpx_apu_write, d, addr, val, size);
        }
    }
}

/* ============================================================
 * Public MMIO API (called from VEH or MMIO hook)
 * addr is offset from APU base (0xFE800000)
 * ============================================================ */

uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size)
{
    if (!d) return 0;
    if (addr >= 0x20000 && addr < 0x30000) {
        return mcpx_apu_vp_read(d, addr - 0x20000, size);
    } else if (addr >= 0x30000 && addr < 0x40000) {
        return mcpx_apu_gp_read(d, addr - 0x30000, size);
    } else if (addr >= 0x50000 && addr < 0x60000) {
        return mcpx_apu_ep_read(d, addr - 0x50000, size);
    } else if (addr < 0x20000) {
        return mcpx_apu_read(d, (hwaddr)addr, size);
    }
    return 0;
}

void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size)
{
    if (!d) return;
    mcpx_apu_dispatch_mmio(d, (hwaddr)addr, val, size, true);
}

/* ============================================================
 * APU Test Tone - Direct waveOut sine generator
 *
 * Bypasses the VP pipeline entirely and writes a 440Hz sine wave
 * directly to the monitor frame_buf. This verifies that waveOut
 * output works correctly.
 * ============================================================ */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

void mcpx_apu_play_test_tone(MCPXAPUState *d)
{
    if (!d) {
        fprintf(stderr, "[APU-TEST] No APU state\n");
        return;
    }

    if (g_test_tone.active) {
        /* Toggle off */
        g_test_tone.active = false;
        fprintf(stderr, "[APU-TEST] Test tone OFF\n");
        return;
    }

    /* 440Hz at 48kHz sample rate */
    g_test_tone.phase = 0.0;
    g_test_tone.phase_inc = 2.0 * M_PI * 440.0 / 48000.0;
    g_test_tone.amplitude = 6000;  /* ~18% of full scale */
    g_test_tone.active = true;

    /* Make sure waveOut is running - enable SECTL and resume APU thread */
    qemu_mutex_lock(&d->lock);
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE & ~NV_PAPU_SECTL_XCNTMODE_OFF;
    d->regs[NV_PAPU_FECTL] = NV_PAPU_FECTL_FEMETHMODE_FREE_RUNNING;
    /* Initialize empty voice lists so VP frame doesn't crash */
    d->regs[NV_PAPU_TVL2D] = 0xFFFF;
    d->regs[NV_PAPU_TVL3D] = 0xFFFF;
    d->regs[NV_PAPU_TVLMP] = 0xFFFF;
    mcpx_apu_resume(d);
    qemu_mutex_unlock(&d->lock);

    fprintf(stderr, "[APU-TEST] Test tone ON - 440Hz sine, amplitude=%d\n",
            g_test_tone.amplitude);
}

/* ============================================================
 * Software mixer - mixes DirectSound buffers to waveOut
 *
 * This bypasses the VP hardware voice pipeline entirely.
 * DirectSound buffers register PCM data here, and the APU
 * frame thread mixes them into the monitor frame_buf.
 * ============================================================ */

static void mixer_init(void)
{
    if (g_mixer_initialized) return;
    InitializeCriticalSection(&g_mixer_cs);
    memset(g_mixer_voices, 0, sizeof(g_mixer_voices));
    g_mixer_initialized = true;
}

int apu_mixer_alloc_voice(void)
{
    if (!g_mixer_initialized) mixer_init();
    EnterCriticalSection(&g_mixer_cs);
    for (int i = 0; i < APU_MIXER_MAX_VOICES; i++) {
        if (!g_mixer_voices[i].active && !g_mixer_voices[i].pcm_data) {
            g_mixer_voices[i].volume = 1.0f;
            g_mixer_voices[i].sample_rate = 44100;
            g_mixer_voices[i].num_channels = 2;
            LeaveCriticalSection(&g_mixer_cs);
            return i;
        }
    }
    LeaveCriticalSection(&g_mixer_cs);
    return -1;
}

void apu_mixer_free_voice(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    apu_mixer_stop(slot);
    g_mixer_voices[slot].pcm_data = NULL;
    g_mixer_voices[slot].pcm_bytes = 0;
    g_mixer_voices[slot].play_offset = 0;
    LeaveCriticalSection(&g_mixer_cs);
}

APUMixerVoice *apu_mixer_get_voice(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return NULL;
    return &g_mixer_voices[slot];
}

int apu_mixer_set_position(int slot, uint32_t byte_offset)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return 0;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    uint32_t frame_bytes = v->num_channels * sizeof(int16_t);
    int valid = (v->num_channels == 1 || v->num_channels == 2) &&
                byte_offset < v->pcm_bytes &&
                byte_offset / frame_bytes < v->pcm_bytes / frame_bytes;
    if (valid) v->play_offset = ((uint64_t)(byte_offset / frame_bytes)) << 16;
    LeaveCriticalSection(&g_mixer_cs);
    return valid;
}

void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping)
{
    if (byte_offset) *byte_offset = 0;
    if (active) *active = 0;
    if (looping) *looping = 0;
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    if (byte_offset) *byte_offset = (uint32_t)(v->play_offset >> 16) *
                                    v->num_channels * sizeof(int16_t);
    if (active) *active = v->active;
    if (looping) *looping = v->active && v->looping;
    LeaveCriticalSection(&g_mixer_cs);
}

void apu_mixer_play(int slot, int looping)
{
    if (g_audio_muted) return;
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    if (!v->pcm_data || (v->num_channels != 1 && v->num_channels != 2) ||
        v->pcm_bytes < v->num_channels * sizeof(int16_t)) {
        LeaveCriticalSection(&g_mixer_cs);
        return;
    }
    v->looping = looping;
    if (!v->active) InterlockedIncrement((volatile LONG *)&g_mixer_active_count);
    v->active = 1;

    static int play_log_count = 0;
    if (play_log_count < 20) {
        fprintf(stderr, "[APU-MIX] Play voice %d: %u bytes, %u ch, %u Hz, vol=%.2f, loop=%d\n",
                slot, v->pcm_bytes, v->num_channels, v->sample_rate, v->volume, looping);
        play_log_count++;
    }
    LeaveCriticalSection(&g_mixer_cs);

    /* The frame thread takes the APU lock before the mixer lock. */
    extern MCPXAPUState *g_state;
    if (g_state) {
        qemu_mutex_lock(&g_state->lock);
        g_state->pause_requested = false;
        qemu_cond_signal(&g_state->cond);
        qemu_mutex_unlock(&g_state->lock);
    }
}

void apu_mixer_stop(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    if (g_mixer_voices[slot].active) {
        g_mixer_voices[slot].active = 0;
        InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
    }
    LeaveCriticalSection(&g_mixer_cs);
}

/* Mix all active voices into frame_buf. Called from mcpx_apu_monitor_frame.
 * Keep 16 fractional bits in a wide offset so buffers can exceed 65536 frames. */
static void mixer_render(int16_t frame_buf[][2], int num_samples)
{
    if (!g_mixer_initialized) return;
    EnterCriticalSection(&g_mixer_cs);

    for (int v = 0; v < APU_MIXER_MAX_VOICES; v++) {
        APUMixerVoice *voice = &g_mixer_voices[v];
        if (!voice->active || !voice->pcm_data || voice->pcm_bytes == 0)
            continue;

        uint32_t total_frames = voice->pcm_bytes / sizeof(int16_t);
        if (voice->num_channels == 2) total_frames /= 2;
        if (total_frames == 0) continue;

        /* Fixed-point 16.16 increment per output sample */
        uint64_t inc = ((uint64_t)voice->sample_rate << 16) / 48000;
        uint64_t pos = voice->play_offset;
        uint64_t end = (uint64_t)total_frames << 16;
        float vol = voice->volume;

        for (int i = 0; i < num_samples; i++) {
            uint32_t src_frame = pos >> 16;

            if (src_frame >= total_frames) {
                if (voice->looping) {
                    pos %= end;
                    src_frame = (uint32_t)(pos >> 16);
                } else {
                    pos = 0;
                    voice->active = 0;
                    InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
                    break;
                }
            }

            int32_t left, right;
            if (voice->num_channels >= 2) {
                left  = (int32_t)(voice->pcm_data[src_frame * 2] * vol);
                right = (int32_t)(voice->pcm_data[src_frame * 2 + 1] * vol);
            } else {
                left = right = (int32_t)(voice->pcm_data[src_frame] * vol);
            }

            /* Accumulate (mix) into frame_buf with clamping */
            int32_t mixed_l = frame_buf[i][0] + left;
            int32_t mixed_r = frame_buf[i][1] + right;
            if (mixed_l > 32767) mixed_l = 32767;
            if (mixed_l < -32768) mixed_l = -32768;
            if (mixed_r > 32767) mixed_r = 32767;
            if (mixed_r < -32768) mixed_r = -32768;
            frame_buf[i][0] = (int16_t)mixed_l;
            frame_buf[i][1] = (int16_t)mixed_r;

            pos += inc;
        }

        voice->play_offset = pos;
        uint32_t end_frame = pos >> 16;
        if (end_frame >= total_frames) {
            if (voice->looping) {
                voice->play_offset = pos % end;
            } else if (voice->active) {
                voice->play_offset = 0;
                voice->active = 0;
                InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
            }
        }
    }
    LeaveCriticalSection(&g_mixer_cs);
}
