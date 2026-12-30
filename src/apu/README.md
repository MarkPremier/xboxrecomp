# xbox_apu — MCPX APU Audio Emulation

Hardware emulation of the Xbox's MCPX APU (Audio Processing Unit), extracted from [xemu](https://github.com/xemu-project/xemu). The APU is a custom chip with three processors:

- **VP (Voice Processor)** — 256 hardware voices, ADPCM/PCM decode, pitch shifting, envelopes, HRTF 3D audio
- **GP (Global Processor)** — DSP for global effects (reverb, chorus). Currently **stubbed** — effects bypass.
- **EP (Encode Processor)** — DSP for AC3/DTS encoding. Currently **stubbed** — passthrough.

Audio output uses Windows XAudio2, with `waveOut` as a fallback, at 48kHz
stereo 16-bit.

## Output and DMA Integration

For integrations with separate memory banks, use
`mcpx_apu_init_standalone_mapped` with the contiguous-bank base and
`xbox_DmaPhysicalPointer`. Voice/descriptor allocations normally occupy that
bank, but payloads can occupy ordinary low RAM. `MmGetPhysicalAddress` records
page provenance so the resolver selects the correct, separate storage for
physical reads/writes, streaming ADPCM copies and diagnostic acknowledgements.
Invalid or mixed-bank extents are reported instead of reading unrelated data.
This provenance model does not implement general physical aliasing when both
banks reuse the same numeric offset.

The legacy `mcpx_apu_init_standalone` constructor retains flat-RAM behavior
for hosts with a single linear physical bank. Other integrations must supply
their actual physical backing or a mapper, not an unrelated virtual mapping.

The VP produces 32 samples per tick. Eight DSP slices assemble one 256-frame
stereo packet, submitted once every 5.33ms. The monitor preserves that packet
and mixes software voices into it; it must not clear hardware output or
generate 1024/2048 replacement frames each tick. Muting clears the packet,
and the inactive-hardware path clears stale VP data before software mixing.

Voice locks synchronize with only that voice's current VP slice. A locked
voice waits while the title updates its buffer, position or resampler;
other voices continue. Natural completion of a non-looping buffer waits
for the resampler's buffered output to reach the mix before notifying the
title, so short effects and the ends of longer sounds are preserved.

The title's idle-voice handler uses `mcpx_apu_voice_idle_begin`/`end` to
recheck whether that voice was restarted while its notification waited.
This covers both interrupt and synchronous DirectSound service. Stale
notifications are ignored; valid idle reports hold the voice guard through
retirement, so a late completion cannot unlink a new playback of the voice.

`RECOMP_APU_EVENT_TRACE=1` logs voice starts, pause/resume, first nonzero
mixed contribution, stops, idle traps and rejected stale idle reports. This
helps distinguish missing starts, silent or unlinked voices, and downstream
output problems. It is off by default.

XAudio2 queue saturation applies backpressure while releasing the APU lock.
The waveOut fallback also waits before reusing an in-flight buffer. Submission
failures and two-second queue stalls are reported and stop host output,
rather than silently dropping packets or overwriting a playing buffer.
Windows waits between packets on a high-resolution timer of the frame
thread's own; the process's timer resolution is left alone.

A title's Stop can spin until its voice is reported idle. The hardware walks
its lists every 0.67ms, but the frames here are made eight at a time, so a
voice the title stops wakes the frame thread and is reported between frames
(`mcpx_apu_vp_report_stopped`). An interrupt the title cannot take at that
instant is tried again for up to a millisecond without sleeping.

A fault inside the emulated APU is contained: that frame or register write
is dropped, the fault logged, and the title goes on. Windows uses structured
exceptions; on Linux the host's SIGSEGV handler must pass faults to
`xbox_PosixMmioFault` and be installed with SA_NODEFER.

The Windows producer uses MMCSS Audio scheduling. Packet deadlines retain
up to eight packet intervals of catch-up rather than discarding time after
each delayed tick. Longer stalls rebase the deadline, and queue backpressure
still bounds submission.

`NV_PAPU_XGSCNT` counts processed 48kHz samples (32 per VP slice), not
100ns clock ticks. The counter wraps as an unsigned 32-bit sample count.

Set `RECOMP_APU_DIAG=1` to log accepted output blocks, stereo frames, nonzero
scalar samples, nonzero hardware samples, peak amplitude, test-tone and mute
state. It also logs voice starts and interval source/routed-contribution
peaks, retaining short-lived effects until the next report. Routed peaks are
per-source contributions, not the final combined DSP output.
`RECOMP_APU_TRACE=1` traces MMIO. Nonzero samples alone do not establish
correct DMA mapping, effects fidelity or a complete soundtrack.
GP/EP remain passthrough stubs; AC97-ready and DSP-ack diagnostic overrides are
not DSP56300 emulation.

### Diagnostic DSP Command Completion

`RECOMP_APU_DSP_ACK` accepts comma-separated aligned physical addresses,
`gp:<byte offset>` or `ep:<byte offset>`. The processor-relative forms resolve
through the programmed scratch scatter/gather table (`GPSADDR`/`EPSADDR`),
with its SGE limit checked before accessing the selected page. These registers
point to tables, not directly to the command buffer.

Command offsets depend on the guest's DSP protocol and are not universal
runtime defaults. Fixed mailbox addresses can become stale when allocation
order changes; processor-relative addressing follows the programmed scratch
allocation. An explicitly empty setting disables acknowledgement.

Diagnostic command acknowledgement runs in the regular APU frame loop after
throttling, independently of voice-front-end execution. Gating acknowledgement
on voice processing can leave a guest audio worker polling the mailbox while
holding a lock after voices stop. Emulator pause still suspends frame servicing.
Acknowledgement scheduling does not add DSP instruction execution.

This mode explicitly logs **diagnostic passthrough** and clears command words
without executing their DSP programs. It does not implement effects or prove
correct command results. Guest audio state transitions, sustained playback,
spatial/effects fidelity and soundtrack coverage require separate validation.
Audible source output alone does not establish complete audio compatibility.

## Sound Without the Chip

`native_sound.h` is the chip's 256 voices as a library, for a title whose
DirectSound is replaced where it reaches the hardware. The host tells it what
DirectSound worked out (formats, bins, volumes, pitch, filters, the filters
that place a sound), gives it the title's own buffers and packets, and starts
and stops the voices; there are no registers, lists, page tables, traps or
effects programs. `xbox_SoundCreate(service)` starts the same output thread
without the emulated processors; `service` is called, as the APU's interrupt
was, when a voice has something to tell (`xbox_SoundEvents`): a stream's slot
that has been played, a sound that has ended.

The voices sound as the emulated ones do: decoding, resampling, low-pass and
placing are the same arithmetic. What the effects programs made of the 32 bins
is a fixed mix here (`xbox_sound_output`), measured from Turok Evolution's; a
title whose programs do more, reverb for one, needs more than that. Envelopes
other than a release, and the LFOs, are not there either. `RECOMP_APU_RESAMPLE`,
`RECOMP_APU_WAV` and `RECOMP_AUDIO_SILENT` work as before, and
`RECOMP_APU_DIAG` prints the time it takes.

## Files

| File | LOC | Purpose |
|------|-----|---------|
| `native_sound.h`, `native_sound.c` | 935 | The voices without the chip, for a replaced DirectSound |
| `apu.h` | 70 | **Public API** — init, shutdown, MMIO, mixer voices |
| `apu_state.h` | 525 | APU state struct (VP, GP, EP, DSP core, 256 voices) |
| `apu_regs.h` | 366 | MCPX APU register definitions and field masks |
| `apu_core.c` | 762 | MMIO handlers, frame thread, waveOut output, test tone |
| `apu_vp.c` | 1,247 | Voice Processor — decode, resample, mix, envelopes, HRTF |
| `apu_dsp.c` | 90 | GP/EP stubs (mixbin 0/1 passthrough) |
| `apu_mmio_hook.c` | 253 | VEH x86-64 instruction decoder for 0xFE800000+ MMIO |
| `apu_shim.h` | 431 | QEMU compatibility (threads, atomics, clocks → Win32) |
| `apu_debug.h` | 104 | Debug logging macros |
| `fpconv.h` | 70 | IEEE 754 float/int conversion utilities |

## Quick Start

```c
#include "apu.h"

// Initialize APU with pointer to Xbox RAM
// (ram_ptr = native pointer to Xbox VA 0x00000000)
MCPXAPUState *apu = mcpx_apu_init_standalone(ram_ptr);

// Test: play a 440Hz sine tone
mcpx_apu_play_test_tone(apu);

// --- OR use the software mixer for direct PCM playback ---

// Allocate a mixer voice
int voice = apu_mixer_alloc_voice();
APUMixerVoice *v = apu_mixer_get_voice(voice);

// Configure it
v->pcm_data = my_pcm_buffer;     // 16-bit signed PCM
v->pcm_bytes = buffer_size;
v->num_channels = 2;              // 1=mono, 2=stereo
v->sample_rate = 44100;           // Source sample rate
v->volume = 0.8f;                 // 0.0 - 1.0

// Play
apu_mixer_play(voice, 1);  // 1 = looping

// Stop and free
apu_mixer_stop(voice);
apu_mixer_free_voice(voice);

// Shutdown
mcpx_apu_shutdown(apu);
```

## Architecture

```
┌─────────────────────────────────────────────────┐
│                    Xbox Game                     │
│  DirectSound API calls (IDirectSound8)           │
└────────────────────┬────────────────────────────┘
                     │ writes to MMIO registers
                     ▼
┌─────────────────────────────────────────────────┐
│              APU Register Space                  │
│  0xFE800000 - 0xFE87FFFF (512 KB)               │
│  Intercepted via VEH (apu_mmio_hook.c)           │
└────────┬───────────┬───────────┬────────────────┘
         │           │           │
         ▼           ▼           ▼
   ┌──────────┐ ┌─────────┐ ┌─────────┐
   │    VP    │ │   GP    │ │   EP    │
   │256 voices│ │  (stub) │ │  (stub) │
   │ ADPCM/  │ │  effects│ │  encode │
   │  PCM    │ │  bypass │ │  bypass │
   └────┬─────┘ └────┬────┘ └────┬────┘
        │             │           │
        └──────┬──────┘───────────┘
               │ mixed samples
               ▼
   ┌──────────────────────────────┐
   │ XAudio2 / waveOut, 48kHz     │
   │ 256-frame stereo packets    │
   └──────────────────────────────┘
```

## Two Audio Paths

### 1. Hardware APU Emulation (MMIO)

For games that program the APU directly. The game writes to MMIO registers at 0xFE800000+, which are intercepted by the VEH hook and routed to the APU emulation:

```c
// Game writes: voice 5, set buffer address
*(uint32_t*)(0xFE802000 + 5 * voice_stride + VOICE_BUF_OFFSET) = buffer_addr;

// VEH intercepts → mcpx_apu_mmio_write() → VP processes voice
```

The VP runs in a separate thread, mixing active voices at the hardware frame rate.

### 2. Software Mixer (Direct API)

For games where you've decoded the audio format yourself and just want to play PCM. The mixer provides 64 voice slots with:

- 16-bit signed PCM input (mono or stereo)
- 16.16 fixed-point resampling (any rate → 48kHz)
- Per-voice volume control
- Looping support

```c
int apu_mixer_alloc_voice(void);                    // Returns slot 0-63, or -1
void apu_mixer_free_voice(int slot);
APUMixerVoice *apu_mixer_get_voice(int slot);       // Configure voice params
void apu_mixer_play(int slot, int looping);          // Start playback
void apu_mixer_stop(int slot);                       // Stop playback
```

## MMIO Hook

The APU MMIO hook (`apu_mmio_hook.c`) uses Windows Vectored Exception Handling to intercept memory accesses to the APU register range:

```
Access to 0xFE800000+
  → Page fault (no physical memory there)
  → VEH handler catches EXCEPTION_ACCESS_VIOLATION
  → Decodes the faulting x86-64 instruction (MOV, ADD, XOR, etc.)
  → Routes to mcpx_apu_mmio_read() or mcpx_apu_mmio_write()
  → Advances RIP past the instruction
  → Resumes execution
```

This allows recompiled code to access APU registers using normal memory operations, exactly as the original Xbox code did.

## Voice Processor Details

The VP processes 256 hardware voices per frame:

- **ADPCM decode**: Xbox ADPCM (4-bit, 64-sample blocks)
- **PCM formats**: 8-bit unsigned, 16-bit signed, 24-bit
- **Pitch**: Log2 fixed-point (4.12 format). Pitch 0 = 48kHz native rate.
- **Envelopes**: Multi-segment amplitude envelopes (attack, decay, sustain, release)
- **HRTF**: Head-Related Transfer Function for 3D positional audio
- **Mixbins**: 32 output channels, voices route to any combination
- **Filters**: Per-voice low-pass/high-pass (IIR biquad)

## Register Map (Key Registers)

```
Offset      Name                   Description
──────────────────────────────────────────────────
0x1000      NV_PAPU_ISTS           Interrupt status
0x1100      NV_PAPU_FECTL          Frontend control
0x2000      NV_PAPU_SECTL          Synth engine control
0x202C      NV_PAPU_VPVADDR        VP voice address base
0x3000+     NV_PAPU_GP*            Global Processor registers
0x4000+     NV_PAPU_EP*            Encode Processor registers
```

Full register definitions in `apu_regs.h`.

## DSP page ownership (Serious Sam)

GP/EP scratch and FIFO tables may contain both contiguous program pages and
ordinary-RAM effects buffers. The host's two banks can share a physical page
number. Resolving every transfer through the currently live contiguous block
redirected Sam's audio effects into later model textures, producing corrupted
pants. Native write watchpoints identified `scatter_gather_rw` as the writer.

Each of the four DSP tables now retains the backing selected by the physical
mapper when its pages are registered. Growing a table preserves existing
bindings; changing a descriptor rebinds that page. Rewriting a table-base
register invalidates its bindings on the APU thread, and shutdown frees them
after that thread joins. Voice/control-structure and sample routing policies
are unchanged. `serious_sam/tests/apu_dma_test.c` exercises mixed banks,
collisions, partial pages, growth, descriptor replacement and re-registration.

## Dependencies

- `qemu_shim.h` (from `../nv2a/`) — QEMU type abstraction layer
- `kernel32.lib` — Win32 threading
- `winmm.lib` — waveOut audio output
- `xaudio2_8.lib`, `ole32.lib` — primary Windows audio output
