/*
 * native_pads.h -- the console's controllers without a USB bus.
 *
 * For a title whose XAPI input calls (XInitDevices, XInputOpen,
 * XInputGetState, ...) are replaced by hand: what those need from the host,
 * with no host controller, no device and no transfers in between. A title that
 * runs its own USB driver uses ohci.h instead; use one or the other.
 */
#ifndef XBOX_NATIVE_PADS_H
#define XBOX_NATIVE_PADS_H

#include <stdint.h>

/* An XINPUT_GAMEPAD, as the title reads it: the buttons, eight analog ones,
 * two sticks. */
#define XBOX_NATIVE_PAD_BYTES 18

/* Start reading host pads for controllers 1 to `count` (1 to 4). Once; a
 * later call changes nothing. */
void xbox_NativePadsStart(int count);

/* A bit for each controller there is. One with nothing behind it on the host
 * is still there and reports nothing pressed. */
uint32_t xbox_NativePadsConnected(void);

/* Controller `pad`'s last state and the count of its changes so far.
 * Returns 0 if there is no such controller. */
int xbox_NativePadState(int pad, uint32_t *packet, uint8_t state[XBOX_NATIVE_PAD_BYTES]);

/* Its motors, 0 to 65535: left (large) and right (small). Returns at once;
 * the reading thread passes them on. */
void xbox_NativePadRumble(int pad, uint16_t left, uint16_t right);

#endif /* XBOX_NATIVE_PADS_H */
