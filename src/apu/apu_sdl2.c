/* SDL2 implementation of the fork's packet-based APU output interface. */
#include "apu_xaudio2.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>

enum {
    AUDIO_RATE = 48000,
    DEVICE_BUFFER_FRAMES = 512,
    PACKET_FRAMES = 256,
    MAX_QUEUED_PACKETS = 16
};

static SDL_AudioDeviceID device;
static int output_mode = XA2_OUTPUT_STEREO;
static unsigned output_channels = 2;

static unsigned channels_for_mode(int mode)
{
    switch (mode) {
    case XA2_OUTPUT_MONO: return 1;
    case XA2_OUTPUT_SURROUND: return 6;
    case XA2_OUTPUT_7_1: return 8;
    default: return 2;
    }
}

int xa2_output(void) { return output_mode; }
int xa2_channels(void) { return output_channels >= 6 ? 6 : 2; }
int xa2_get_buffer_size(void) { return DEVICE_BUFFER_FRAMES; }
int xa2_is_active(void) { return device != 0; }

static SDL_AudioDeviceID open_device(unsigned channels)
{
    SDL_AudioSpec want = {
        .freq = AUDIO_RATE,
        .format = AUDIO_S16SYS,
        .channels = channels,
        .samples = DEVICE_BUFFER_FRAMES,
    };
    SDL_AudioSpec obtained;
    /* Let SDL convert rate and format. For surround, verify that SDL's
     * output stream actually opened with the requested channel count. */
    int changes = channels >= 6 ? SDL_AUDIO_ALLOW_CHANNELS_CHANGE : 0;
    SDL_AudioDeviceID opened = SDL_OpenAudioDevice(NULL, 0, &want, &obtained, changes);
    if (opened && obtained.channels != channels) {
        SDL_CloseAudioDevice(opened);
        return 0;
    }
    return opened;
}

static int init_output(int mode)
{
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    const char *headless = getenv("RECOMP_HEADLESS");
    if (headless && *headless && *headless != '0')
        SDL_setenv("SDL_AUDIODRIVER", "dummy", 0);

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "[SDL2] audio init failed: %s\n", SDL_GetError());
        return 0;
    }

    SDL_AudioSpec preferred = {0};
#if SDL_VERSION_ATLEAST(2, 24, 0)
    if (mode == XA2_OUTPUT_AUTO || mode == XA2_OUTPUT_SURROUND || mode == XA2_OUTPUT_7_1)
        SDL_GetDefaultAudioInfo(NULL, &preferred, 0);
#endif
    if (mode == XA2_OUTPUT_AUTO)
        mode = preferred.channels >= 8 ? XA2_OUTPUT_7_1 :
               preferred.channels >= 6 ? XA2_OUTPUT_SURROUND : XA2_OUTPUT_STEREO;
    if (preferred.channels && mode == XA2_OUTPUT_7_1 && preferred.channels < 8)
        mode = XA2_OUTPUT_SURROUND;
    if (preferred.channels && mode == XA2_OUTPUT_SURROUND && preferred.channels < 6)
        mode = XA2_OUTPUT_STEREO;

    unsigned channels = channels_for_mode(mode);
    device = open_device(channels);
    if (!device && mode == XA2_OUTPUT_7_1) {
        mode = XA2_OUTPUT_SURROUND;
        channels = channels_for_mode(mode);
        device = open_device(channels);
    }
    if (!device && mode != XA2_OUTPUT_STEREO) {
        mode = XA2_OUTPUT_STEREO;
        channels = channels_for_mode(mode);
        device = open_device(channels);
    }
    if (!device) {
        fprintf(stderr, "[SDL2] opening audio device failed: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return 0;
    }
    output_mode = mode;
    output_channels = channels;
    fprintf(stderr, "[SDL2] audio initialized: %s, %d Hz, %u channels\n",
            SDL_GetCurrentAudioDriver(), AUDIO_RATE, output_channels);
    return 1;
}

int xa2_set_output(int mode)
{
    /* The guest sets its mixer layout from this return value before boot. */
    if (!device && mode != XA2_OUTPUT_STEREO)
        init_output(mode);
    return output_mode;
}

int xa2_init(void)
{
    return device || init_output(XA2_OUTPUT_STEREO);
}

void xa2_shutdown(void)
{
    if (!device)
        return;
    SDL_CloseAudioDevice(device);
    device = 0;
    output_mode = XA2_OUTPUT_STEREO;
    output_channels = 2;
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    if (!device || !samples || num_samples <= 0 ||
        num_samples > DEVICE_BUFFER_FRAMES)
        return -1;

    unsigned frame_bytes = output_channels * sizeof(int16_t);
    Uint32 bytes = (Uint32)num_samples * frame_bytes;
    Uint32 queued = SDL_GetQueuedAudioSize(device);
    if (queued + bytes > MAX_QUEUED_PACKETS * PACKET_FRAMES * frame_bytes)
        return 0;
    int16_t remapped[DEVICE_BUFFER_FRAMES * 8];
    if (output_channels == 1) {
        for (int i = 0; i < num_samples; i++)
            remapped[i] = (samples[i * 2] + samples[i * 2 + 1]) / 2;
        samples = remapped;
    } else if (output_channels == 8) {
        /* SDL's 7.1 order is FL FR FC LFE BL BR SL SR. Duplicate the
         * title's surround pair into the side pair, as XAudio2 does. */
        for (int i = 0; i < num_samples; i++) {
            const int16_t *from = samples + i * 6;
            int16_t *to = remapped + i * 8;
            for (int ch = 0; ch < 6; ch++) to[ch] = from[ch];
            to[6] = from[4];
            to[7] = from[5];
        }
        samples = remapped;
    }
    if (SDL_QueueAudio(device, samples, bytes) != 0) {
        fprintf(stderr, "[SDL2] queuing audio failed: %s\n", SDL_GetError());
        return -1;
    }
    if (SDL_GetAudioDeviceStatus(device) == SDL_AUDIO_PAUSED &&
        queued + bytes >= DEVICE_BUFFER_FRAMES * frame_bytes)
        SDL_PauseAudioDevice(device, 0);
    return 1;
}

int xa2_queued(void)
{
    if (!device)
        return -1;
    const Uint32 packet_bytes = PACKET_FRAMES * output_channels * sizeof(int16_t);
    return (int)((SDL_GetQueuedAudioSize(device) + packet_bytes - 1) / packet_bytes);
}
