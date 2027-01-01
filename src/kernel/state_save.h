/*
 * The whole of a running title, saved and put back.
 *
 * A title calls xbox_StateTake and xbox_StateGive from its game thread, at one
 * and the same point of its main loop: there the guest's memory, the thread's
 * registers and the few tables this runtime keeps for the guest (its heap, its
 * handles, its timers, its voices, the graphics state) are all there is. Code
 * is not in the state: a pointer to a guest function is its address on the
 * console, whatever the host's build.
 *
 * Only for a title with the native graphics queue (gpu_queue.h) and the native
 * sound (native_sound.h): the emulated chips' own state is not saved. One with
 * guest threads of its own running is refused.
 *
 * Every module that keeps something for the guest has one function that goes
 * over it, called in three passes: XBOX_STATE_SAVE writes it out, _CHECK reads
 * it without changing anything (and refuses what could not be put back), and
 * _LOAD puts it back. A load that _CHECK refuses has changed nothing.
 */
#ifndef XBOXRECOMP_STATE_SAVE_H
#define XBOXRECOMP_STATE_SAVE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { XBOX_STATE_SAVE, XBOX_STATE_CHECK, XBOX_STATE_LOAD };

typedef struct XboxState {
    int pass;
    const char *refused;                /* why not, or NULL */
    uint8_t *data;
    size_t size, room;                  /* written so far, allocated */
    size_t at, end;                     /* the open block's rest, reading */
    size_t open;                        /* the open block's header, writing */
} XboxState;

/* Opens the block `name` (up to 15 characters), in place of the one that was
 * open. Reading: 0 if there is none of this version. */
int  xbox_StateBlock(XboxState *state, const char *name, uint32_t version);
/* The live data at `data`, saved or put back; _CHECK only passes over it. */
void xbox_StateBytes(XboxState *state, void *data, size_t bytes);
/* A copy the module works with: read in _CHECK as well. */
void xbox_StateValue(XboxState *state, void *data, size_t bytes);
/* Reading: what is left of the open block. */
size_t xbox_StateLeft(const XboxState *state);
void xbox_StateRefuse(XboxState *state, const char *why);

/* A variable of the title's host code, in a block of its own: one that is not
 * there, or was of another size, is cleared. */
void xbox_StateVariable(XboxState *state, const char *name, void *data, size_t bytes);

/* The title's own part, called in each pass with the rest held still. */
typedef void (*XboxStateVisit)(XboxState *state);

/* Takes the state: NULL and a reason, or the bytes (free() them). */
uint8_t *xbox_StateTake(XboxStateVisit title, size_t *size, const char **why);
/* Puts it back. 0 and a reason if it cannot be; nothing has changed then. */
int xbox_StateGive(const uint8_t *data, size_t size, XboxStateVisit title, const char **why);

/* A file of one state: written beside `path` first, then in its place. The
 * file is checked in full when it is read. */
int xbox_StateWriteFile(const char *path, const uint8_t *data, size_t size);
uint8_t *xbox_StateReadFile(const char *path, size_t *size, const char **why);

/* A guest file that the host makes anew at each start (its contents may differ
 * from those the state was taken with): `path` as the title opens it. Its
 * contents are kept in the state, and a copy beside it takes its place when
 * they differ. */
void xbox_StateKeepFile(const char *path);

/* The handles, events and timers alive now, to the log. */
void xbox_StateReport(void);

/* ---- the modules' parts ---- */
void xbox_MemoryState(XboxState *state);
void xbox_BridgeState(XboxState *state);
void xbox_BridgeStateDone(XboxState *state);     /* after _CHECK or _LOAD, whatever came of it */
void xbox_ClockState(XboxState *state);
void xbox_GpuStateVisit(XboxState *state);
void xbox_SoundState(XboxState *state);
void xbox_SoundHold(int on);                     /* nothing is mixed meanwhile */
int  xbox_SoundInUse(void);

#ifdef __cplusplus
}
#endif
#endif
