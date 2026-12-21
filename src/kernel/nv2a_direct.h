/* The renderer's direct path on the Direct3D 12 and Vulkan layers.
 *
 * Each game draw uploads its vertices, indices and constants. Through the
 * Direct3D 11 interface that is a Map of a dynamic buffer, a copy, an Unmap,
 * and a buffer bound per stage, all turned by the layer into its own upload
 * memory. Here the renderer writes into that memory itself and binds it by
 * place: no buffer objects, no Map, no per-stage binding.
 *
 * Memory comes from the layer's upload ring for the command list being
 * recorded. `reserve` first makes room for all of a draw's uploads, so that
 * none of the draw's `allocate` calls waits for the GPU (which would begin
 * another list between them). Memory bound on a later list than the one it
 * was allocated on is copied to that list's first (rare: a readback between
 * the upload and the draw). Bound memory stays bound until the renderer binds
 * something else in its place through either interface. All calls on the
 * renderer's thread. */
#pragma once
#include <stdint.h>

typedef struct Nv2aDirectMemory {
    uint8_t *cpu;       /* write-combined: write it, never read it */
    uint64_t gpu;       /* Direct3D 12: its GPU address */
    uint64_t buffer;    /* Vulkan: its VkBuffer */
    uint64_t offset;    /* Vulkan: where in the buffer */
    uint64_t serial;    /* the list it belongs to */
    uint32_t size;
} Nv2aDirectMemory;

typedef struct Nv2aDirect {
    void *self;
    /* Room for `bytes` of allocations (each 256-byte aligned at most) without
     * waiting; false when that is more than the direct path takes. */
    int (*reserve)(void *self, uint32_t bytes);
    int (*allocate)(void *self, uint32_t bytes, uint32_t align, Nv2aDirectMemory *out);
    /* The list being recorded: memory of another may not be reused. */
    uint64_t (*serial)(void *self);
    /* Constant buffer `slot` of the vertex, pixel and geometry shaders
     * (`stages`: 1 vertex, 2 pixel, 4 geometry), `memory` from its start. */
    void (*constants)(void *self, uint32_t slot, uint32_t stages, const Nv2aDirectMemory *memory);
    /* Vertex buffer 0 at the start of `memory`, `stride` apart; 32-bit
     * indices `index_at` bytes in (UINT32_MAX: none). */
    void (*geometry)(void *self, const Nv2aDirectMemory *memory, uint32_t stride, uint32_t index_at);
} Nv2aDirect;
