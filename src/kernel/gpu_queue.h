/*
 * The host's graphics queue: what a title's native graphics library hands to
 * the render thread.
 *
 * A title whose Direct3D library runs as recompiled code writes the graphics
 * chip's command stream, and the kernel layer reads that stream back
 * (nv2a_pb_scan.c, nv2a_pb_exec.c). A title that replaces the library with
 * native functions uses this instead: state goes straight into the fields of
 * GpuState (gpu_state.h), and a draw, a clear or a present is one record. There
 * is no command encoding, no channel, no interrupt and no register behind it.
 *
 * One thread records, the render thread reads, in order. Vertices in buffers
 * and textures stay where the title keeps them and are read when the draw is
 * made, so a title must not change them before then: it waits on the serial it
 * recorded after the last use (xbox_GpuFence, xbox_GpuWait).
 *
 * xbox_GpuStart picks one of two uses:
 *   GPU_QUEUE_DRAW     the render thread is started and draws the queue.
 *   GPU_QUEUE_COMPARE  the title still sends its commands to the chip as well;
 *                      at every draw, clear and present those make, the queue
 *                      is run up to its own next one and the two states are
 *                      compared. Nothing is drawn from the queue.
 */
#ifndef XBOXRECOMP_GPU_QUEUE_H
#define XBOXRECOMP_GPU_QUEUE_H

#include <stddef.h>
#include <stdint.h>
#include "gpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { GPU_QUEUE_OFF, GPU_QUEUE_DRAW, GPU_QUEUE_COMPARE };

int  xbox_GpuStart(int use);
int  xbox_GpuQueueUse(void);

/* Where the bytes behind an address the title gives its graphics library are. */
uint32_t xbox_GpuAddress(uint32_t physical);

/* `bytes` (a multiple of 4) at `offset` in GpuState. */
void xbox_GpuPut(size_t offset, const void *data, size_t bytes);
void xbox_GpuSet32(size_t offset, uint32_t value);
#define GPU_SET(field, value)       xbox_GpuSet32(offsetof(GpuState, field), (uint32_t)(value))
#define GPU_PUT(field, data, bytes) xbox_GpuPut(offsetof(GpuState, field), (data), (bytes))

/* `count` vertex program instructions (4 words each) from `slot` on. */
void xbox_GpuProgram(uint32_t slot, const uint32_t *words, uint32_t count);

/* Draws, with the primitive types of the chip and of Xbox Direct3D (1 points
 * to 10 polygon). */
void xbox_GpuDraw(uint32_t primitive, uint32_t first, uint32_t count);
void xbox_GpuDrawIndexed(uint32_t primitive, const uint16_t *indices, uint32_t count);
/* Vertices copied into the queue; the attributes set describe one of them. */
void xbox_GpuDrawInline(uint32_t primitive, const void *vertices, uint32_t dwords);
/* A list of draws the title has in memory, ready made: guest address, bytes. */
void xbox_GpuDrawList(uint32_t address, uint32_t bytes);

void xbox_GpuClear(uint32_t flags);
/* Textures the title will soon draw with, by their Data, Format and Size words:
 * made a few at a time between frames (a loading screen's). A new list takes
 * the last one's place. */
void xbox_GpuPreloadTextures(const uint32_t (*textures)[3], uint32_t count);
int  xbox_GpuPreloading(void);               /* some are still to be made */
void xbox_GpuMarker(uint32_t value);
/* A copy between surfaces: guest addresses, bytes a row, rows. */
void xbox_GpuCopy(uint32_t to, uint32_t to_pitch, uint32_t from, uint32_t from_pitch,
                  uint32_t row_bytes, uint32_t rows);
/* Visibility tests: how many pixels of the draws between the two pass the
 * depth test. The answer goes to the 16 bytes at guest address `answer` as the
 * chip wrote it: a 64-bit time, the count, then 0 in the last word, which is
 * the title's sign that it is there. */
void xbox_GpuVisibilityBegin(void);
void xbox_GpuVisibilityEnd(uint32_t answer);
/* The frame is finished: show it. */
void xbox_GpuPresent(void);

/* A serial that xbox_GpuDone reaches when everything recorded so far has been
 * drawn from. xbox_GpuWait returns at once if it already has. */
uint32_t xbox_GpuFence(void);
uint32_t xbox_GpuDone(void);
void     xbox_GpuWait(uint32_t serial);
/* Everything recorded so far may be read by the render thread now. */
void xbox_GpuFlush(void);

/* The reader's side (nv2a_pb_exec.c). */
enum {
    GPU_OP_SKIP, GPU_OP_PUT, GPU_OP_PROGRAM, GPU_OP_DRAW, GPU_OP_DRAW_INDEXED,
    GPU_OP_DRAW_INLINE, GPU_OP_DRAW_LIST, GPU_OP_CLEAR, GPU_OP_MARKER,
    GPU_OP_COPY, GPU_OP_PRESENT, GPU_OP_FENCE, GPU_OP_VISIBILITY
};
typedef struct GpuRecord {
    uint32_t op, bytes;                 /* bytes: all of it, header included */
    uint32_t data[];
} GpuRecord;
const GpuRecord *gpu_queue_next(int wait);   /* NULL: nothing yet (or, waiting, asked to stop) */
void gpu_queue_took(const GpuRecord *record);
void gpu_queue_reached(uint32_t serial);
void gpu_queue_run(void);                    /* the render thread, in nv2a_pb_exec.c */

#ifdef __cplusplus
}
#endif
#endif
