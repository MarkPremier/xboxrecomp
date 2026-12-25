/*
 * native_pads.c -- the console's controllers without a USB bus (native_pads.h).
 *
 * A thread of its own reads the host, as a read can block for milliseconds
 * (XInput asked about an empty slot), and the title picks up the last state
 * whenever it asks. Controller 1, which the keyboard and mouse share, is read
 * every 4 ms, the interval a real one reports at; the others every 16.
 */
#include "native_pads.h"
#include "usb_gamepad.h"

#include "../platform/xbox_winnt.h"
#include <stdio.h>
#include <string.h>

#define READ_MS     4
#define REST_READS  4           /* the others: one read in this many */

extern void xbox_KbmSetMousePolls(int polls);

typedef struct {
    uint8_t state[XBOX_NATIVE_PAD_BYTES];
    uint32_t packet;
    uint32_t rumble;            /* wanted: left above, right below */
} NativePad;

static NativePad s_pads[USB_GAMEPAD_MAX];
static CRITICAL_SECTION s_lock;
static int s_count;

static void read_pad(int pad)
{
    uint8_t report[20];         /* its id and length, then the state */
    uint32_t rumble;
    if (usb_gamepad_report(pad, report, sizeof report) != (int)sizeof report) return;
    EnterCriticalSection(&s_lock);
    if (memcmp(s_pads[pad].state, report + 2, XBOX_NATIVE_PAD_BYTES)) {
        memcpy(s_pads[pad].state, report + 2, XBOX_NATIVE_PAD_BYTES);
        s_pads[pad].packet++;
    }
    rumble = s_pads[pad].rumble;
    LeaveCriticalSection(&s_lock);
    usb_gamepad_rumble(pad, (uint16_t)(rumble >> 16), (uint16_t)rumble);   /* only a change reaches the host */
}

/* Until the next read is due: READ_MS after the last was, not after it ended,
 * so the reads keep their rate. */
static void rest(void)
{
    static LARGE_INTEGER frequency;
    static LONGLONG next;
    LARGE_INTEGER now;
    LONGLONG period, left;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    period = frequency.QuadPart * READ_MS / 1000;
    next += period;
    if (next <= now.QuadPart || next > now.QuadPart + period) {
        if (now.QuadPart - next < 4 * period && next <= now.QuadPart) return;   /* a little late: catch up */
        next = now.QuadPart + period;
    }
    left = (next - now.QuadPart) * 1000000 / frequency.QuadPart;                /* microseconds */
#if defined(_WIN32)
    /* Sleep ends on the system's 15.6 ms tick. */
    static HANDLE timer;
    static int tried;
    LARGE_INTEGER due;
    if (!tried) {
        tried = 1;
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* high resolution */, TIMER_ALL_ACCESS);
    }
    due.QuadPart = -left * 10;
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
        WaitForSingleObject(timer, 100);
        return;
    }
#endif
    Sleep((DWORD)((left + 999) / 1000));
}

static DWORD WINAPI pads_thread(LPVOID unused)
{
    unsigned reads;
    int pad;
    (void)unused;
    for (reads = 0;; reads++) {
        read_pad(0);
        if (reads % REST_READS == 0)
            for (pad = 1; pad < s_count; pad++) read_pad(pad);
        rest();
    }
    return 0;
}

void xbox_NativePadsStart(int count)
{
    HANDLE thread;
    if (s_count) return;
    s_count = count < 1 ? 1 : count > USB_GAMEPAD_MAX ? USB_GAMEPAD_MAX : count;
    InitializeCriticalSection(&s_lock);
    /* The mouse as a stick deflects it by the counts since the last read:
     * taken every 16 ms, as over the emulated bus, not at every read. */
    xbox_KbmSetMousePolls(16 / READ_MS);
    thread = CreateThread(NULL, 0, pads_thread, NULL, 0, NULL);
    if (thread) CloseHandle(thread);
    else fprintf(stderr, "[PAD] no thread to read the controllers with\n");
    fprintf(stderr, "[PAD] %d controllers, native\n", s_count);
}

uint32_t xbox_NativePadsConnected(void)
{
    return s_count ? (1u << s_count) - 1u : 0u;
}

int xbox_NativePadState(int pad, uint32_t *packet, uint8_t state[XBOX_NATIVE_PAD_BYTES])
{
    if (pad < 0 || pad >= s_count) return 0;
    EnterCriticalSection(&s_lock);
    *packet = s_pads[pad].packet;
    memcpy(state, s_pads[pad].state, XBOX_NATIVE_PAD_BYTES);
    LeaveCriticalSection(&s_lock);
    return 1;
}

void xbox_NativePadRumble(int pad, uint16_t left, uint16_t right)
{
    if (pad < 0 || pad >= s_count) return;
    EnterCriticalSection(&s_lock);
    s_pads[pad].rumble = (uint32_t)left << 16 | right;
    LeaveCriticalSection(&s_lock);
}
