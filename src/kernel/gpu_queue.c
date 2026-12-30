/* The host's graphics queue (gpu_queue.h): a ring of records, one writer and
 * one reader. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"                     /* threads and events, on either system */
#include "gpu_queue.h"

/* The title may run a frame and a bit ahead: a busy frame of Turok Evolution
 * records some 2 MB. */
#define RING_BYTES (32u * 1024u * 1024u)
/* The writer shows its progress this often without being asked, so the render
 * thread draws along with it rather than after it. */
#define SHOW_BYTES (16u * 1024u)

#if defined(_MSC_VER)
#define LOAD64(p)     ((uint64_t)ReadAcquire64((volatile LONG64 const *)(p)))
#define STORE64(p, v) WriteRelease64((volatile LONG64 *)(p), (LONG64)(v))
#define LOAD32(p)     ((uint32_t)ReadAcquire((volatile LONG const *)(p)))
#define STORE32(p, v) WriteRelease((volatile LONG *)(p), (LONG)(v))
#define FENCE()       MemoryBarrier()
#else
#define LOAD64(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define STORE64(p, v) __atomic_store_n((p), (uint64_t)(v), __ATOMIC_RELEASE)
#define LOAD32(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define STORE32(p, v) __atomic_store_n((p), (uint32_t)(v), __ATOMIC_RELEASE)
#define FENCE()       __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif

static uint8_t *s_ring;
static int s_use;

/* The writer's own line, the reader's own line, and what each shows the other:
 * positions count bytes ever written, the ring offset is the remainder. */
static struct { uint64_t at, shown, limit; uint32_t serial; uint8_t pad[36]; } w;
static struct { uint64_t at; uint8_t pad[56]; } r;
static volatile uint64_t s_written;     static uint8_t pad0[56];
static volatile uint64_t s_read;        static uint8_t pad1[56];
static volatile uint32_t s_done;
static volatile uint32_t s_reader_sleeps;
/* What the writer sleeps for, and the position or serial that ends it: the
 * reader wakes it once, there. Waking it for every record on the way cost the
 * render thread more than the drawing, the more the faster the title ran. */
enum { AWAKE, FOR_ROOM, FOR_FENCE };
static volatile uint32_t s_writer_sleeps, s_wanted_serial;
static volatile uint64_t s_wanted_position;
static HANDLE s_more, s_less;

int xbox_GpuQueueUse(void) { return s_use; }

static DWORD WINAPI render_thread(LPVOID unused)
{
    (void)unused;
    gpu_queue_run();
    return 0;
}

int xbox_GpuStart(int use)
{
    if (s_use || use == GPU_QUEUE_OFF) return s_use == use;
    (void)pad0; (void)pad1;
    s_ring = (uint8_t *)malloc(RING_BYTES);
    s_more = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_less = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!s_ring || !s_more || !s_less) {
        fprintf(stderr, "[GPU] the graphics queue could not be made\n");
        return 0;
    }
    w.limit = RING_BYTES;
    s_use = use;
    if (use == GPU_QUEUE_DRAW) {
        HANDLE thread = CreateThread(NULL, 0, render_thread, NULL, 0, NULL);
        if (!thread) {
            fprintf(stderr, "[GPU] the render thread could not be started\n");
            s_use = GPU_QUEUE_OFF;
            return 0;
        }
        CloseHandle(thread);
    }
    fprintf(stderr, "[GPU] native graphics queue: %s\n", use == GPU_QUEUE_DRAW ? "drawing" : "comparing");
    return 1;
}

/* ---- writer ---- */

static void show(void)
{
    if (w.shown == w.at) return;
    w.shown = w.at;
    STORE64(&s_written, w.at);
    FENCE();                                /* the store before the look at the sleeper */
    if (LOAD32(&s_reader_sleeps)) SetEvent(s_more);
}

void xbox_GpuFlush(void) { if (s_use) show(); }

/* Until the reader is at `position` or past it. */
static void wait_read(uint64_t position)
{
    unsigned spins = 0;
    show();
    while (LOAD64(&s_read) < position) {
        if (spins++ < 200) { YieldProcessor(); continue; }
        STORE64(&s_wanted_position, position);
        STORE32(&s_writer_sleeps, FOR_ROOM);
        FENCE();
        if (LOAD64(&s_read) < position) WaitForSingleObject(s_less, 2);
        STORE32(&s_writer_sleeps, AWAKE);
    }
}

/* Room for one record of `payload` bytes, written in place; it counts once
 * the next record is asked for or the writer shows its progress, both of
 * which come after the caller has filled it. */
static uint32_t *record(uint32_t op, uint32_t payload)
{
    uint32_t bytes = (uint32_t)sizeof(GpuRecord) + ((payload + 3u) & ~3u);
    uint32_t offset;
    GpuRecord *out;
    if (w.at - w.shown >= SHOW_BYTES || s_use == GPU_QUEUE_COMPARE) show();
    if (bytes > RING_BYTES / 4u) {
        fprintf(stderr, "[GPU] a record of %u bytes does not fit the queue\n", bytes);
        abort();
    }
    offset = (uint32_t)(w.at % RING_BYTES);
    if (offset + bytes + sizeof(GpuRecord) > RING_BYTES) {     /* start again at the front */
        uint32_t rest = RING_BYTES - offset;
        if (w.at + rest > w.limit) {
            wait_read(w.at + rest - RING_BYTES);
            w.limit = LOAD64(&s_read) + RING_BYTES;
        }
        out = (GpuRecord *)(s_ring + offset);
        out->op = GPU_OP_SKIP;
        out->bytes = rest;
        w.at += rest;
        offset = 0;
    }
    if (w.at + bytes > w.limit) {
        w.limit = LOAD64(&s_read) + RING_BYTES;
        if (w.at + bytes > w.limit) {
            wait_read(w.at + bytes - RING_BYTES);
            w.limit = LOAD64(&s_read) + RING_BYTES;
        }
    }
    out = (GpuRecord *)(s_ring + offset);
    out->op = op;
    out->bytes = bytes;
    w.at += bytes;
    return out->data;
}

void xbox_GpuSet32(size_t offset, uint32_t value)
{
    uint32_t *data = record(GPU_OP_PUT, 8);
    data[0] = (uint32_t)offset;
    data[1] = value;
}

void xbox_GpuPut(size_t offset, const void *source, size_t bytes)
{
    uint32_t *data = record(GPU_OP_PUT, 4u + (uint32_t)bytes);
    data[0] = (uint32_t)offset;
    memcpy(data + 1, source, bytes);
}

void xbox_GpuProgram(uint32_t slot, const uint32_t *words, uint32_t count)
{
    uint32_t *data = record(GPU_OP_PROGRAM, 8u + count * 16u);
    data[0] = slot;
    data[1] = count;
    memcpy(data + 2, words, count * 16u);
}

void xbox_GpuDraw(uint32_t primitive, uint32_t first, uint32_t count)
{
    uint32_t *data = record(GPU_OP_DRAW, 12);
    data[0] = primitive;
    data[1] = first;
    data[2] = count;
}

void xbox_GpuDrawIndexed(uint32_t primitive, const uint16_t *indices, uint32_t count)
{
    uint32_t *data = record(GPU_OP_DRAW_INDEXED, 8u + count * 2u);
    data[0] = primitive;
    data[1] = count;
    memcpy(data + 2, indices, count * 2u);
}

void xbox_GpuDrawInline(uint32_t primitive, const void *vertices, uint32_t dwords)
{
    uint32_t *data = record(GPU_OP_DRAW_INLINE, 8u + dwords * 4u);
    data[0] = primitive;
    data[1] = dwords;
    memcpy(data + 2, vertices, dwords * 4u);
}

void xbox_GpuDrawList(uint32_t address, uint32_t bytes)
{
    uint32_t *data = record(GPU_OP_DRAW_LIST, 8);
    data[0] = address;
    data[1] = bytes;
}

void xbox_GpuClear(uint32_t flags)  { record(GPU_OP_CLEAR, 4)[0] = flags; }
void xbox_GpuMarker(uint32_t value) { record(GPU_OP_MARKER, 4)[0] = value; }

void xbox_GpuCopy(uint32_t to, uint32_t to_pitch, uint32_t from, uint32_t from_pitch,
                  uint32_t row_bytes, uint32_t rows)
{
    uint32_t *data = record(GPU_OP_COPY, 24);
    data[0] = to;   data[1] = to_pitch;
    data[2] = from; data[3] = from_pitch;
    data[4] = row_bytes;
    data[5] = rows;
}

void xbox_GpuVisibilityBegin(void) { record(GPU_OP_VISIBILITY, 4)[0] = 0; }

void xbox_GpuVisibilityEnd(uint32_t answer)
{
    record(GPU_OP_VISIBILITY, 4)[0] = answer;
    show();                             /* the title will ask for it soon */
}

void xbox_GpuPresent(void)
{
    record(GPU_OP_PRESENT, 0);
    show();
}

uint32_t xbox_GpuFence(void)
{
    uint32_t serial = ++w.serial;
    record(GPU_OP_FENCE, 4)[0] = serial;
    return serial;
}

uint32_t xbox_GpuDone(void) { return LOAD32(&s_done); }

void xbox_GpuWait(uint32_t serial)
{
    unsigned spins = 0;
    if ((int32_t)(LOAD32(&s_done) - serial) >= 0) return;
    show();
    while ((int32_t)(LOAD32(&s_done) - serial) < 0) {
        if (spins++ < 200) { YieldProcessor(); continue; }
        STORE32(&s_wanted_serial, serial);
        STORE32(&s_writer_sleeps, FOR_FENCE);
        FENCE();
        if ((int32_t)(LOAD32(&s_done) - serial) < 0) WaitForSingleObject(s_less, 2);
        STORE32(&s_writer_sleeps, AWAKE);
    }
}

/* ---- reader ---- */

const GpuRecord *gpu_queue_next(int wait)
{
    static uint64_t seen;
    const GpuRecord *next;
    for (;;) {
        if (r.at == seen) {
            unsigned spins = 0;
            while ((seen = LOAD64(&s_written)) == r.at) {
                if (!wait) return NULL;
                if (spins++ < 400) { YieldProcessor(); continue; }
                STORE32(&s_reader_sleeps, 1);
                FENCE();
                if (LOAD64(&s_written) == r.at) WaitForSingleObject(s_more, 2);
                STORE32(&s_reader_sleeps, 0);
            }
        }
        next = (const GpuRecord *)(s_ring + (uint32_t)(r.at % RING_BYTES));
        if (next->op != GPU_OP_SKIP) return next;
        gpu_queue_took(next);
    }
}

void gpu_queue_took(const GpuRecord *record)
{
    static uint64_t shown;
    int wanted;
    r.at += record->bytes;
    wanted = LOAD32(&s_writer_sleeps) == FOR_ROOM && r.at >= LOAD64(&s_wanted_position);
    /* Often enough that a writer short of room finds it, not for every
     * four-byte record. */
    if (r.at - shown >= 64u * 1024u || (wanted && shown < LOAD64(&s_wanted_position))) {
        shown = r.at;
        STORE64(&s_read, r.at);
        FENCE();
        if (LOAD32(&s_writer_sleeps) == FOR_ROOM && r.at >= LOAD64(&s_wanted_position)) SetEvent(s_less);
    }
}

void gpu_queue_reached(uint32_t serial)
{
    STORE32(&s_done, serial);
    FENCE();
    if (LOAD32(&s_writer_sleeps) == FOR_FENCE && (int32_t)(serial - LOAD32(&s_wanted_serial)) >= 0) SetEvent(s_less);
}
