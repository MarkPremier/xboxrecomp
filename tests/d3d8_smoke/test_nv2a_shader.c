#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <windows.h>
#include "kernel/nv2a_gpu.h"
#include "kernel/state_save.h"
#include "kernel/xbox_memory_layout.h"
#include "d3d/d3d8_swizzle.h"

uint32_t nv2a_gpu_test_rebind(void);

void nv2a_pb_exec_method(uint32_t subchannel, uint32_t method, uint32_t parameter);
void nv2a_pb_run(uint32_t put_address);
void nv2a_pb_exec_flush(void);

/* Guest RAM, mapped twice as on the console: at guest address 0 and again in
 * the contiguous window (0x80000000), where the pushbuffer walker reads. */
#define MEMORY_BYTES 0x20000u
#define CONTIGUOUS_WINDOW 0x80000000u
static uint32_t *memory;
static uint32_t nv2a_registers[0x1000000 / sizeof(uint32_t)];
static int failures;
uint32_t g_xbox_image_lo, g_xbox_image_hi;
size_t g_xbox_total_ram = MEMORY_BYTES;
size_t g_xbox_map_size;
void (*g_xbox_path_hook)(const char *xbox_path);
unsigned long long g_cba_calls, g_cba_iters;

ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)memory; }
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
int xbox_ContigBlockCount(void) { return 0; }
int xbox_ContiguousOwnsHead(uint32_t offset) { (void)offset; return 0; }
int xbox_ContigApuOwned(uint32_t offset) { (void)offset; return 0; }
int xbox_ApuContigTouched(uint32_t physical) { (void)physical; return 0; }
int xbox_DmaBankOf(uint64_t physical) { (void)physical; return 0; }
int xbox_ContigOwnsOffset(uint64_t physical) { (void)physical; return 0; }
uint32_t xbox_HeapBlockSize(uint32_t guest_va) { (void)guest_va; return 0; }
void xbox_DumpArenas(uint32_t address, uint32_t count) { (void)address; (void)count; }
uint32_t xbox_ContiguousBlockSize(uint32_t guest_va)
{
    (void)guest_va;
    return 0; /* The harness has no contiguous allocations. */
}

uint8_t *xbox_DmaPhysicalPointer(uint64_t physical, uint32_t bytes)
{
    if (physical >= MEMORY_BYTES || bytes > MEMORY_BYTES - physical)
        return NULL;
    return (uint8_t *)memory + (size_t)physical;
}

volatile uint32_t *xbox_Nv2aRegisterPointer(uint32_t offset, uint32_t bytes)
{
    if ((offset & 3u) || offset >= sizeof nv2a_registers
            || bytes > sizeof nv2a_registers - offset)
        return NULL;
    return nv2a_registers + offset / sizeof(uint32_t);
}

int xbox_Nv2aSoftwareMethod(uint32_t parameter, uint32_t depth_clear,
                            uint32_t color_clear)
{
    fprintf(stderr, "Unexpected guest software method in shader harness: "
            "0x%08X (depth=0x%08X, color=0x%08X)\n",
            parameter, depth_clear, color_clear);
    exit(EXIT_FAILURE);
}

void xbox_Nv2aSoftwareMethodReport(void)
{
    /* No guest software callbacks are registered by this harness. */
}
int xbox_Nv2aSoftwareMethodDeferred(uint32_t parameter, uint32_t depth_clear,
                                   uint32_t color_clear)
{
    return xbox_Nv2aSoftwareMethod(parameter, depth_clear, color_clear);
}
int xbox_Nv2aSoftwareMethodPending(void) { return 0; }
void xbox_Nv2aAcknowledgeHandshakes(void) {}
void xbox_Nv2aFlipPacingReport(void) {}
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch) { if (pitch) *pitch = 0; return 0; }
long xbox_Nv2aVblankCount(void) { return 0; }
int xbox_Nv2aVblankSchedule(long long *epoch, long long *period) { (void)epoch; (void)period; return 0; }
void xbox_Nv2aVblankAtFlip(void) {}
void xbox_FramebufferWindowSet(uint32_t address, uint32_t pitch) { (void)address; (void)pitch; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowPresent(uint32_t address, uint32_t pitch) { (void)address; (void)pitch; }
void *xbox_FramebufferWindowHandle(void) { return NULL; }
void xbox_FramebufferSize(uint32_t *width, uint32_t *height) { *width = 640; *height = 480; }
const uint32_t *xbox_FramebufferPixels(uint32_t *width, uint32_t *height) { *width = *height = 0; return NULL; }
int xbox_FramebufferWantsPixels(void) { return 0; }
void xbox_FramebufferSetDirectPresent(void) {}
void xbox_FramebufferFrameShown(void) {}
void xbox_Nv2aFrameCounterFlip(void) {}
/* No state is saved here. */
int xbox_StateBlock(XboxState *state, const char *name, uint32_t version) { (void)state; (void)name; (void)version; return 0; }
void xbox_StateBytes(XboxState *state, void *data, size_t bytes) { (void)state; (void)data; (void)bytes; }
void xbox_StateRefuse(XboxState *state, const char *why) { (void)state; (void)why; }

typedef struct TestVertex {
    float position[4], diffuse[4], texture0[4], texture1[4];
} TestVertex;

static int map_memory(void)
{
    HANDLE section = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, MEMORY_BYTES, NULL);
    int attempt;
    if (!section) return 0;
    for (attempt = 0; attempt < 16; attempt++) {
        /* Somewhere with room for both; another thread may take it between. */
        uint8_t *base = VirtualAlloc(NULL, (size_t)CONTIGUOUS_WINDOW + MEMORY_BYTES, MEM_RESERVE, PAGE_NOACCESS);
        if (!base) return 0;
        VirtualFree(base, 0, MEM_RELEASE);
        memory = MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, MEMORY_BYTES, base);
        if (!memory) continue;
        if (MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, MEMORY_BYTES, base + CONTIGUOUS_WINDOW)) return 1;
        UnmapViewOfFile(memory);
        memory = NULL;
    }
    return 0;
}

static void check(const char *name, int condition)
{
    if (!condition) { printf("FAIL: %s\n", name); failures++; }
}

/* Names both colours on failure, so a wrong shader can be told from a
 * rounding difference or a draw that never happened. */
static void check_color(const char *name, uint32_t actual, uint32_t expected)
{
    if (actual != expected) {
        printf("FAIL: %s: got %08X, expected %08X\n", name, actual, expected);
        failures++;
    }
}

/* As check_color, one step allowed in each channel: a value halfway between
 * two (0.5 is 127.5 steps) may round either way in the GPU's blending. */
static int color_near(uint32_t actual, uint32_t expected)
{
    uint32_t shift;
    for (shift = 0; shift < 32; shift += 8)
        if (abs((int)((actual >> shift) & 255u) - (int)((expected >> shift) & 255u)) > 1) return 0;
    return 1;
}

static void check_color_near(const char *name, uint32_t actual, uint32_t expected)
{
    if (!color_near(actual, expected)) check_color(name, actual, expected);
}

static void method(uint32_t address, uint32_t parameter)
{
    nv2a_pb_exec_method(0, address, parameter);
}

static void float_method(uint32_t address, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    method(address, bits);
}

static void upload_program(void)
{
    const uint32_t program[4][4] = {
        {0, (3u << 21) | 0x1Bu, (2u << 26) | (0x1Bu << 2), (3u << 28) | 0xF800u},
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3)},
        {0, (1u << 21) | (9u << 9) | 0x1Bu, 2u << 26, 0xF800u | (9u << 3)},
        {0, (1u << 21) | (10u << 9) | 0x1Bu, 2u << 26, 0xF800u | (10u << 3) | 1u}
    };
    uint32_t instruction, component;
    method(0x1E9C, 0);
    for (instruction = 0; instruction < 4; instruction++)
        for (component = 0; component < 4; component++)
            method(0x0B00 + component * 4, program[instruction][component]);
    method(0x1EA0, 0);
    method(0x1E94, 6);
    method(0x1EA4, 0);
    float_method(0x0B80, 2);
    float_method(0x0B84, 2);
    float_method(0x0B88, 0);
    float_method(0x0B8C, 0);
}

static void bind_texture(uint32_t stage, uint32_t address, uint32_t color)
{
    uint32_t base = 0x1B00 + stage * 64;
    memory[address / 4] = color;
    method(base, address);
    method(base + 4, 0x12u << 8);
    method(base + 8, 0x303);
    method(base + 12, 1u << 30);
    method(base + 16, 4u << 16);
    method(base + 28, 0x00010001);
}

static void draw(uint32_t primitive, uint32_t count)
{
    method(0x17FC, primitive);
    method(0x1810, (count - 1) << 24);
    method(0x17FC, 0);
    {
        extern void nv2a_pb_exec_flush(void);
        nv2a_pb_exec_flush();
    }
}

/* The pushbuffer: what nv2a_pb_run reads from GET, where the last kick left
 * it, to PUT. Its state lives across kicks, so the tests write one after
 * another into the same buffer as a title does. */
#define PUSHBUFFER 0x10000u
#define SUBROUTINE 0x1C000u
static uint32_t pushbuffer_put = PUSHBUFFER;

static void push(uint32_t word)
{
    memory[pushbuffer_put / 4] = word;
    pushbuffer_put += 4;
}

static void kick(void)
{
    nv2a_pb_run(CONTIGUOUS_WINDOW | pushbuffer_put);
    nv2a_pb_exec_flush();
}

static void push_clear(uint32_t color)
{
    push((1u << 18) | 0x1D90); push(color);
    push((1u << 18) | 0x1D94); push(0xF0);
}

static void fill_surface(void)
{
    uint32_t index;
    for (index = 0; index < 64; index++) memory[0x1000 / 4 + index] = 0x11223344;
}

static int surface_is(uint32_t color)
{
    return memory[0x1000 / 4] == color && memory[0x1000 / 4 + 63] == color;
}

static void surface_setup(void)
{
    method(0x0200, 8u << 16); method(0x0204, 8u << 16);
    method(0x0208, 0x28); method(0x020C, 32u | (32u << 16));
    method(0x0210, 0x1000); method(0x0214, 0x2000);
}

static void test_pushbuffer_packets(void)
{
    uint32_t split, index;
    surface_setup();
    kick(); /* The first only tells the walker where GET is. */
    for (split = 1; split < 4; split++) {
        uint32_t packet[4], word;
        packet[0] = (3u << 18) | 0x1D8C;
        packet[1] = 0xFFFFFFA6; packet[2] = 0xFFA1B2C0 + split; packet[3] = 0xF0;
        fill_surface();
        for (word = 0; word < split; word++) push(packet[word]);
        kick();
        check("partial method packet does not clear prematurely", surface_is(0x11223344));
        for (; word < 4; word++) push(packet[word]);
        kick();
        check("split incrementing packet preserves parameters", surface_is(0xFFA1B2C0 + split));
    }
    push(0x40000000u | (2u << 18) | 0x1D90); kick();
    push(0xFF123456); kick();
    push(0xFFABCDEF); push((1u << 18) | 0x1D94); push(0xF0); kick();
    check("split nonincrementing packet retains method", surface_is(0xFFABCDEF));
    for (index = 0; index < 2; index++) {
        /* The clear at the end of the ring would show if the head's, after
         * the jump, did not run. Both forms of the jump. The padding keeps
         * the second lap's PUT off its GET, which would mean an empty ring. */
        push(0); push(0); kick();
        push_clear(0xFF102030);
        push(index ? 0x20000000u | PUSHBUFFER : PUSHBUFFER | 1u);
        pushbuffer_put = PUSHBUFFER;
        push_clear(0xFF506070 + index);
        kick();
        check("ring jump completes tail packet and wrapped head", surface_is(0xFF506070 + index));
    }
    {
        uint32_t *called = memory + SUBROUTINE / 4;
        called[0] = (1u << 18) | 0x1D90; called[1] = 0xFF102030;
        called[2] = (1u << 18) | 0x1D94; called[3] = 0xF0; called[4] = 0x00020000;
    }
    push(SUBROUTINE | 2u); kick();
    check("DMA call executes subroutine before reaching caller PUT", surface_is(0xFF102030));
    push_clear(0xFFABCDEF); kick();
    check("DMA return resumes caller packet", surface_is(0xFFABCDEF));
}

/* Words no title sends on purpose. The walker must neither crash nor hang,
 * and the next kick must run: it drops what is left of the bad one. */
static void test_invalid_pushbuffer_packets(void)
{
    static const char *names[] = {"jump out of memory", "jump to itself", "call from a called buffer",
                                  "return without a call", "reserved command"};
    uint32_t index;
    for (index = 0; index < sizeof names / sizeof names[0]; index++) {
        uint32_t *called = memory + SUBROUTINE / 4;
        char name[96];
        memset(called, 0, 64);
        switch (index) {
        case 0: push(0x0FFFFFFDu); break;
        case 1: push(pushbuffer_put | 1u); break;
        case 2: push(SUBROUTINE | 2u); called[0] = (SUBROUTINE + 16) | 2u; called[4] = SUBROUTINE | 1u; break;
        case 3: push(0x00020000u); break;
        case 4: push(0xFFFFFFFFu); break;
        }
        push(0); kick();
        push_clear(0xFF405060 + index); kick();
        snprintf(name, sizeof name, "pushbuffer goes on after a %s", names[index]);
        check(name, surface_is(0xFF405060 + index));
    }
}

static uint32_t pixel(uint32_t horizontal, uint32_t vertical)
{
    return memory[0x1000 / 4 + vertical * 8 + horizontal];
}

static uint32_t gpu_decode_calls;

static int gpu_decode(void *context, uint32_t horizontal, uint32_t vertical, uint32_t *color)
{
    (void)horizontal; (void)vertical;
    gpu_decode_calls++;
    memcpy(color, context, sizeof *color);
    return 1;
}

/* Depth as written: exact for Z. A w-buffer's is worked out from 1/W, and
 * may come out one step short once cut to a whole number. */
static uint32_t written_depth(uint32_t stored, uint32_t expected, uint32_t w_buffer)
{
    return w_buffer && stored + 1u == expected ? stored : expected;
}

static void test_gpu_depth_minimal(void)
{
    uint32_t color[64], depth[64], iteration, vertex;
    uint32_t saved_color[64], saved_depth[64];
    uint32_t texel = 0xFFFF0000;
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    state.color = (uint8_t *)color; state.depth = (uint8_t *)depth;
    state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = state.depth_pitch = 32; state.bytes_per_pixel = 4;
    state.depth_format = 2; state.depth_enable = state.depth_mask = 1; state.depth_function = 0x201;
    state.color_mask = 0x01010101;
    state.textures[0].source = (const uint8_t *)&texel; state.textures[0].source_bytes = 4;
    state.textures[0].width = state.textures[0].height = 1; state.textures[0].pitch = 4; state.textures[0].linear = 1;
    state.textures[0].decode_context = &texel; state.textures[0].decode = gpu_decode;
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    for (vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].position[2] = 100; vertices[vertex].position[3] = 1;
        vertices[vertex].diffuse[0] = 1; vertices[vertex].diffuse[3] = 1;
        vertices[vertex].texture[0][3] = 1;
    }
    for (iteration = 0; iteration < 20; iteration++) {
        uint32_t pixel;
        uint32_t scenario = iteration % 4, path = iteration / 4;
        state.width = state.clip_width = 2u + iteration % 7;
        state.combiners.control = path ? 1 : 0; state.stage_program = path >= 2 ? 1 : 0;
        state.combiners.rgb_input[0] = path == 4 ? 0x08040000 : path >= 2 ? 0x08200000 : 0x04200000;
        state.combiners.final_input[0] = path >= 3 ? 0x0000000C : 0;
        state.combiners.final_input[1] = path >= 3 ? 0x00001C80 : 0;
        state.combiners.alpha_input[0] = 0x00002014;
        state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
        for (pixel = 0; pixel < 64; pixel++) { color[pixel] = 0xFF000000; depth[pixel] = 0xFFFFFF5A; }
        state.depth_format = scenario < 2 ? 2 : 1;
        state.control0 = scenario & 1 ? 0x10000 : 0;
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].position[2] = 100;
            vertices[vertex].position[3] = scenario & 1 ? 100.0f : 1.0f;
        }
        if (path == 4) {
            state.depth_enable = 0;
            for (vertex = 0; vertex < 3; vertex++) vertices[vertex].position[2] = 0;
            check("minimal warm shader without depth", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
            state.depth_enable = 1;
            for (vertex = 0; vertex < 3; vertex++) vertices[vertex].position[2] = 100;
        }
        check("minimal hardware depth draw accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check_color("minimal hardware depth draw color", color[9], 0xFFFF0000);
        if (state.depth_format == 2) {
            printf("depth path %u Z24/W%u: %08X\n", path, scenario & 1, depth[9]);
            check("minimal hardware Z24/W-depth", depth[9] == 0x0000645A);
        } else {
            uint16_t stored; memcpy(&stored, (uint8_t *)depth + 32 + 2, 2);
            printf("depth path %u Z16/W%u: %u\n", path, scenario & 1, stored);
            check("minimal hardware Z16/W-depth", stored == 100);
        }
                memcpy(saved_color, color, sizeof color); memcpy(saved_depth, depth, sizeof depth);
                nv2a_gpu_flush(); nv2a_gpu_flush();
                check("unchanged repeated flush draw accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
                check("unchanged refresh preserves complete color and pitched depth",
                            memcmp(saved_color, color, sizeof color) == 0 && memcmp(saved_depth, depth, sizeof depth) == 0);
        nv2a_gpu_flush();
        color[9] = 0xFF010203; color[63] = 0xFF123456;
        if (state.depth_format == 2) depth[9] = 0x000032A6;
        else { uint16_t near_depth = 50; memcpy((uint8_t *)depth + 34, &near_depth, 2); }
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].position[2] = 75;
            vertices[vertex].position[3] = scenario & 1 ? 75.0f : 1.0f;
        }
        check("retained surface observes CPU depth mutation", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check("retained CPU color survives updated depth occlusion", color[9] == 0xFF010203 && color[63] == 0xFF123456);
        nv2a_gpu_flush();
        if (state.depth_format == 2) depth[9] = 0x000096A6;
        else { uint16_t far_depth = 150; memcpy((uint8_t *)depth + 34, &far_depth, 2); }
        check("retained surface observes subsequent CPU depth clear", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check("retained refreshed depth admits nearer fragment", color[9] == 0xFFFF0000 && color[63] == 0xFF123456);
        if (state.depth_format == 2) check("retained Z24 refresh preserves CPU stencil", depth[9] == 0x00004BA6);
        else { uint16_t stored; memcpy(&stored, (uint8_t *)depth + 34, 2); check("retained Z16 refresh writes guest depth", stored == 75); }
        nv2a_gpu_flush(); state.depth_mask = 0;
        color[9] = 0xFF010203;
        if (state.depth_format == 2) depth[9] = 0x000032A6;
        else { uint16_t near_depth = 50; memcpy((uint8_t *)depth + 34, &near_depth, 2); }
        check("read-only depth observes CPU mutation", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check_color("read-only mutated depth occludes fragment", color[9], 0xFF010203);
        nv2a_gpu_flush();
        if (state.depth_format == 2) depth[9] = 0x00004BA6;
        else { uint16_t restored_depth = 75; memcpy((uint8_t *)depth + 34, &restored_depth, 2); }
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].position[2] = 60;
            vertices[vertex].position[3] = scenario & 1 ? 60.0f : 1.0f;
        }
        check("read-only depth restored to old snapshot draw accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check("old snapshot cannot hide a subsequent CPU depth change", color[9] == 0xFFFF0000 && color[63] == 0xFF123456);
        if (state.depth_format == 2) check("read-only depth retains restored stencil and depth", depth[9] == 0x00004BA6);
        else { uint16_t stored; memcpy(&stored, (uint8_t *)depth + 34, 2); check("read-only Z16 depth remains restored", stored == 75); }
        state.depth_mask = 1;
        nv2a_gpu_flush();
        state.color_mask = iteration & 1 ? 0xFEFEFEFE : 0;
        check("color-masked depth draw accepted", nv2a_gpu_draw(&state, vertices, 3));
        color[9] = 0xFF314159;
        memcpy(saved_color, color, sizeof color);
        nv2a_gpu_flush();
        check("color-masked draw does not publish stale color", memcmp(saved_color, color, sizeof color) == 0);
        if (state.depth_format == 2) check("color-masked draw still publishes Z24 depth", depth[9] == (written_depth(depth[9] >> 8, 60, scenario & 1) << 8 | 0xA6));
        else { uint16_t stored; memcpy(&stored, (uint8_t *)depth + 34, 2); check("color-masked draw still publishes Z16 depth", stored == written_depth(stored, 60, scenario & 1)); }
          state.depth_mask = 0;
          check("draw with both output write masks disabled accepted", nv2a_gpu_draw(&state, vertices, 3));
          color[9] = 0xFF271828;
          memcpy(saved_color, color, sizeof color); memcpy(saved_depth, depth, sizeof depth);
          nv2a_gpu_flush(); nv2a_gpu_flush();
          check("output-masked draw preserves complete guest color and depth",
              memcmp(saved_color, color, sizeof color) == 0 && memcmp(saved_depth, depth, sizeof depth) == 0);
          state.depth_mask = 1;
        state.color_mask = 0x01010101;
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].position[2] = 45;
            vertices[vertex].position[3] = scenario & 1 ? 45.0f : 1.0f;
        }
        check("pending color write draw accepted", nv2a_gpu_draw(&state, vertices, 3));
        state.color_mask = 0;
        check("masked draw after pending color write accepted", nv2a_gpu_draw(&state, vertices, 3));
        nv2a_gpu_flush();
        check_color("masked draw preserves pending color publication", color[9], 0xFFFF0000);
        state.color_mask = 0x01010101;
        if (iteration & 1) nv2a_gpu_invalidate();
        state.clip_x = state.clip_y = state.clip_width = state.clip_height = 1;
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].position[2] = 30;
            vertices[vertex].position[3] = scenario & 1 ? 30.0f : 1.0f;
        }
        check("one-pixel scissor depth draw accepted", nv2a_gpu_draw(&state, vertices, 3));
        color[0] = 0xFF314159;
        color[9] = 0xFF010203;
        memcpy(saved_color, color, sizeof color); saved_color[9] = 0xFFFF0000;
        if (state.depth_format == 2) depth[0] = 0x000005B7;
        else { uint16_t outside_depth = 5; memcpy(depth, &outside_depth, 2); }
        memcpy(saved_depth, depth, sizeof depth);
        nv2a_gpu_flush();
        if (state.depth_format == 2) saved_depth[9] = written_depth(depth[9] >> 8, 30, scenario & 1) << 8 | 0xA6;
        else {
            uint16_t inside_depth;
            memcpy(&inside_depth, (uint8_t *)depth + 34, 2);
            inside_depth = (uint16_t)written_depth(inside_depth, 30, scenario & 1);
            memcpy((uint8_t *)saved_depth + 34, &inside_depth, 2);
        }
        check("scissored color publication preserves all outside pixels", memcmp(saved_color, color, sizeof color) == 0);
        check("scissored depth publication preserves all outside pixels", memcmp(saved_depth, depth, sizeof depth) == 0);
        state.clip_x = state.clip_y = 0; state.clip_height = 8;
        state.clip_width = state.width;
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].position[2] = 15;
            vertices[vertex].position[3] = scenario & 1 ? 15.0f : 1.0f;
        }
        check("CPU mutation outside scissor refreshes retained resources", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_flush();
        check("outside CPU depth mutation occludes later fragment", color[0] == 0xFF314159 && color[9] == 0xFFFF0000);
        state.clip_width = state.clip_height = 1;
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].position[2] = 2;
            vertices[vertex].position[3] = scenario & 1 ? 2.0f : 1.0f;
        }
        check("first accumulated scissor draw accepted", nv2a_gpu_draw(&state, vertices, 3));
        state.clip_x = state.clip_y = 1;
        check("second accumulated scissor draw accepted", nv2a_gpu_draw(&state, vertices, 3));
        color[63] = 0xFF271828;
        color[1] = 0xFF173205;
        if (state.depth_format == 2) depth[1] = 0x000011CD;
        else { uint16_t gap_depth = 17; memcpy((uint8_t *)depth + 2, &gap_depth, 2); }
        nv2a_gpu_flush();
        check("accumulated scissors publish both color writes", color[0] == 0xFFFF0000 && color[9] == 0xFFFF0000 && color[63] == 0xFF271828);
        check_color("disjoint scissors preserve CPU color in their gap", color[1], 0xFF173205);
        if (state.depth_format == 2) check("disjoint scissors preserve CPU Z24 and stencil in their gap", depth[1] == 0x000011CD);
        else { uint16_t stored; memcpy(&stored, (uint8_t *)depth + 2, 2); check("disjoint scissors preserve CPU Z16 in their gap", stored == 17); }
        if (state.depth_format == 2) check("accumulated scissors publish both depth writes", depth[0] == 0x000002B7 && depth[9] == 0x000002A6);
        else {
            uint16_t first_depth, second_depth;
            memcpy(&first_depth, depth, 2); memcpy(&second_depth, (uint8_t *)depth + 34, 2);
            check("accumulated scissors publish both Z16 writes", first_depth == 2 && second_depth == 2);
        }
        state.clip_x = state.width + 1; state.clip_y = 0;
        check("scissor outside viewport draw accepted", nv2a_gpu_draw(&state, vertices, 3));
        color[9] = 0xFF161803;
        memcpy(saved_color, color, sizeof color); memcpy(saved_depth, depth, sizeof depth);
        nv2a_gpu_flush(); nv2a_gpu_flush();
        check("empty effective scissor preserves complete guest output",
              memcmp(saved_color, color, sizeof color) == 0 && memcmp(saved_depth, depth, sizeof depth) == 0);
        state.clip_x = state.clip_y = 0; state.clip_height = 8;
        nv2a_gpu_invalidate();
    }
}

static void test_gpu_scissor_coverage(void)
{
    uint32_t color[544], depth[544], expected_color[544], expected_depth[544];
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    uint32_t vertex, pixel, pass;
    state.color = (uint8_t *)color; state.depth = (uint8_t *)depth;
    state.width = 67; state.height = 4; state.pitch = state.depth_pitch = 272;
    state.bytes_per_pixel = 4; state.depth_format = 2;
    state.color_mask = 0x01010101; state.depth_enable = state.depth_mask = 1; state.depth_function = 0x207;
    for (pixel = 0; pixel < 544; pixel++) { color[pixel] = 0xFF000000; depth[pixel] = 0xFFFFFFA5; }
    vertices[1].position[0] = vertices[2].position[1] = 128;
    for (vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].position[2] = 3; vertices[vertex].position[3] = 1;
        vertices[vertex].diffuse[0] = vertices[vertex].diffuse[3] = 1;
    }
    for (pass = 0; pass < 3; pass++) {
        state.clip_x = 61; state.clip_y = 0; state.clip_width = 5; state.clip_height = 1;
        check("word-boundary scissor accepted", nv2a_gpu_draw(&state, vertices, 3));
        state.clip_x = 3; state.clip_y = 1; state.clip_width = 1;
        check("non-word-aligned second row scissor accepted", nv2a_gpu_draw(&state, vertices, 3));
        if (pass == 2) {
            state.clip_x = state.clip_y = 0; state.clip_width = 67; state.clip_height = 2;
            check("containing scissor replaces fragmented coverage", nv2a_gpu_draw(&state, vertices, 3));
        }
        color[60] = 0xFF314159; depth[60] = 0x000011CD;
        color[67] = 0xFF271828; depth[67] = 0x000012B7;
        memcpy(expected_color, color, sizeof color); memcpy(expected_depth, depth, sizeof depth);
        if (pass == 2) {
            uint32_t row;
            for (row = 0; row < 2; row++)
                for (pixel = 0; pixel < 67; pixel++) {
                    expected_color[row * 68 + pixel] = 0xFFFF0000;
                    expected_depth[row * 68 + pixel] = 0x00000300 | (expected_depth[row * 68 + pixel] & 255);
                }
        } else {
            for (pixel = 61; pixel < 66; pixel++) {
                expected_color[pixel] = 0xFFFF0000; expected_depth[pixel] = 0x000003A5;
            }
            expected_color[71] = 0xFFFF0000; expected_depth[71] = 0x000003A5;
        }
        nv2a_gpu_flush();
        check("coverage spans preserve exact color and row padding", memcmp(expected_color, color, sizeof color) == 0);
        check("coverage spans preserve exact depth stencil and row padding", memcmp(expected_depth, depth, sizeof depth) == 0);
    }
    nv2a_gpu_invalidate();
    state.width = 64; state.pitch = 256;
    state.depth = NULL; state.depth_enable = state.depth_mask = 0;
    state.clip_x = 0; state.clip_y = 1; state.clip_width = 64; state.clip_height = 2;
    for (pass = 0; pass < 3; pass++) {
        if (pass == 2) nv2a_gpu_invalidate();
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].diffuse[0] = pass == 1 ? 0 : 1;
            vertices[vertex].diffuse[1] = pass == 1 ? 1 : 0;
        }
        check("packed full-width partial-height scissor accepted", nv2a_gpu_draw(&state, vertices, 3));
        color[0] = 0xFF314159 + pass; color[255] = 0xFF271828 + pass;
        memcpy(expected_color, color, sizeof color);
        for (pixel = 64; pixel < 192; pixel++) expected_color[pixel] = pass == 1 ? 0xFF00FF00 : 0xFFFF0000;
        nv2a_gpu_flush();
        check("packed publication preserves outside rows and allocation tail", memcmp(expected_color, color, sizeof color) == 0);
    }
    nv2a_gpu_invalidate();
    state.width = state.clip_width = 128; state.pitch = 512;
    state.depth = (uint8_t *)depth; state.depth_enable = state.depth_mask = 1;
    vertices[1].position[0] = vertices[2].position[1] = 256;
    for (uint32_t format = 1; format <= 2; format++) {
        state.depth_format = format; state.depth_pitch = format == 1 ? 256 : 512;
        for (pixel = 0; pixel < 544; pixel++) {
            color[pixel] = 0xFF000000; depth[pixel] = 0xFFFFFF00 | (pixel & 255);
        }
        for (pass = 0; pass < 3; pass++) {
            if (pass == 2) nv2a_gpu_invalidate();
            for (vertex = 0; vertex < 3; vertex++) {
                vertices[vertex].position[2] = (float)(3 + pass);
                vertices[vertex].diffuse[0] = 1; vertices[vertex].diffuse[1] = 0;
            }
            check("packed depth partial-height scissor accepted", nv2a_gpu_draw(&state, vertices, 3));
            color[0] = 0xFF314159 + pass; color[511] = 0xFF271828 + pass;
            if (format == 1) {
                ((uint16_t *)depth)[0] = (uint16_t)(123 + pass);
                ((uint16_t *)depth)[511] = (uint16_t)(456 + pass);
            } else {
                depth[0] = 0x000011CD + pass; depth[511] = 0x000012B7 + pass;
            }
            memcpy(expected_color, color, sizeof color); memcpy(expected_depth, depth, sizeof depth);
            for (pixel = 128; pixel < 384; pixel++) {
                expected_color[pixel] = 0xFFFF0000;
                if (format == 1) ((uint16_t *)expected_depth)[pixel] = (uint16_t)(3 + pass);
                else expected_depth[pixel] = ((3 + pass) << 8) | (expected_depth[pixel] & 255);
            }
            nv2a_gpu_flush();
            check("packed depth draw preserves outside color rows and tail", memcmp(expected_color, color, sizeof color) == 0);
            check("packed depth publication preserves stencil outside rows and tail", memcmp(expected_depth, depth, sizeof depth) == 0);
        }
        nv2a_gpu_invalidate();
    }
}

static int gpu_decode_cube(void *context, uint32_t face, uint32_t horizontal, uint32_t vertical, uint32_t *color)
{
    (void)horizontal; (void)vertical;
    *color = ((const uint32_t *)context)[face * 32];
    return 1;
}

static int gpu_decode_grid(void *context, uint32_t horizontal, uint32_t vertical, uint32_t *color)
{
    *color = ((const uint32_t *)context)[vertical * 4 + horizontal];
    return 1;
}

/* A 4x4 texture as a swizzled format has it in memory. */
static void swizzle_grid(uint32_t swizzled[16], const uint32_t texels[16])
{
    xbox_swizzle_rect((uint8_t *)swizzled, (const uint8_t *)texels, 4, 4, 4);
}

static void test_gpu_cube(void)
{
    uint32_t swizzled[16];
    static const float directions[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
    static const uint32_t colors[6] = {0xFFFF0000,0xFF00FF00,0xFF0000FF,0xFFFFFF00,0xFF00FFFF,0xFFFF00FF};
    uint32_t color[64] = {0}, cube[192] = {0}, face, vertex;
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    state.color = (uint8_t *)color; state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.stage_program = 3; state.combiners.control = 1;
    state.combiners.rgb_input[0] = 0x08200000; state.combiners.alpha_input[0] = 0x00002018;
    state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0xC; state.combiners.final_input[1] = 0x1C80;
    state.textures[0].source = (const uint8_t *)cube; state.textures[0].source_bytes = sizeof cube;
    state.textures[0].width = state.textures[0].height = 1; state.textures[0].format = 6;
    state.textures[0].cube = 1; state.textures[0].face_stride = 128;
    state.textures[0].decode_context = cube; state.textures[0].decode_face = gpu_decode_cube;
    for (face = 0; face < 6; face++) cube[face * 32] = colors[face];
    for (vertex = 0; vertex < 3; vertex++) vertices[vertex].position[3] = 1;
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    for (face = 0; face < 6; face++) {
        for (vertex = 0; vertex < 3; vertex++) memcpy(vertices[vertex].texture[0], directions[face], sizeof directions[face]);
        check("native cube face accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check_color("native cube face orientation and color", color[9], colors[face]);
    }
    cube[5 * 32] = 0xFF804020;
    check("native mutated cube accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("native cube cache observes source mutation", color[9], 0xFF804020);
    nv2a_gpu_invalidate();
    {
        const float projective_coordinates[5][4] = {{1.5f,0,0,2},{0,4,0,2},{0,-4,0,2},{-4,0,0,2},{4,0,0,2}};
        const uint32_t expected_faces[5] = {0,2,3,4,5};
        state.stage_program = 1;
        for (face = 0; face < 5; face++) {
            for (vertex = 0; vertex < 3; vertex++) memcpy(vertices[vertex].texture[0], projective_coordinates[face], sizeof projective_coordinates[face]);
            check("projective coordinates on cube accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
            check_color("projective cube coordinates divide by Q", color[9], cube[expected_faces[face] * 32]);
        }
        state.stage_program = 3;
        nv2a_gpu_invalidate();
    }
    {
        const float projected_directions[6][3] = {{2,0.5f,-0.5f},{-2,0.5f,1},{0.5f,2,-1},
                                                  {1,-2,1},{0.5f,0.5f,2},{-1,0.5f,-2}};
        const uint32_t expected_texels[6] = {5,6,9,10,5,6};
        for (face = 0; face < 16; face++) cube[face] = 0xFF000000u | ((face + 1) * 0x00090703u);
        swizzle_grid(swizzled, cube); state.textures[0].source = (const uint8_t *)swizzled;
        state.textures[0].cube = 0; state.textures[0].face_stride = 0;
        state.textures[0].width = state.textures[0].height = 4; state.textures[0].pitch = 16;
        state.textures[0].source_bytes = 64; state.textures[0].decode = gpu_decode_grid;
        for (face = 0; face < 6; face++) {
            for (vertex = 0; vertex < 3; vertex++) memcpy(vertices[vertex].texture[0], projected_directions[face], sizeof projected_directions[face]);
            check("cube coordinates on 2D texture accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
            check_color("cube coordinates project to correct 2D texel", color[9], cube[expected_texels[face]]);
        }
        cube[6] = 0x00804020; swizzle_grid(swizzled, cube); state.textures[0].format = 0x1E;
        check("projected XRGB texture accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check_color("projected XRGB texture forces opaque alpha", color[9], 0xFF804020);
        nv2a_gpu_invalidate();
        state.stage_program = 1; state.textures[0].format = 6;
        for (vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].texture[0][0] = 1.375f; vertices[vertex].texture[0][1] = -0.375f;
            vertices[vertex].texture[0][3] = 1;
        }
        for (uint32_t repetition = 0; repetition < 2; repetition++) {
            for (uint32_t address_u = 1; address_u <= 3; address_u++) {
                for (uint32_t address_v = 1; address_v <= 3; address_v++) {
                    const uint32_t columns[3] = {1,2,3}, rows[3] = {2,1,0};
                    state.textures[0].address_u = address_u; state.textures[0].address_v = address_v;
                    check("cached sampler transition accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
                    check_color("cached sampler preserves wrap mirror clamp", color[9], cube[rows[address_v - 1] * 4 + columns[address_u - 1]]);
                }
            }
        }
        nv2a_gpu_invalidate();
    }
}

static void test_gpu_dxt(void)
{
    const uint32_t formats[3] = {0xC,0xE,0xF};
    uint32_t color[64] = {0}, decoded = 0xFFFF00FF, format, vertex;
    uint8_t blocks[768] = {0};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    state.color = (uint8_t *)color; state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.stage_program = 1; state.combiners.control = 1;
    state.combiners.rgb_input[0] = 0x08200000; state.combiners.alpha_input[0] = 0x00002018;
    state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0xC; state.combiners.final_input[1] = 0x1C80;
    state.textures[0].source = blocks; state.textures[0].width = state.textures[0].height = 4;
    state.textures[0].decode = gpu_decode; state.textures[0].decode_context = &decoded;
    for (vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].position[3] = vertices[vertex].texture[0][3] = 1;
        vertices[vertex].texture[0][0] = vertices[vertex].texture[0][1] = 0.5f;
    }
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    for (format = 0; format < 3; format++) {
        uint32_t offset = format ? 8 : 0;
        memset(blocks, 0, sizeof blocks);
        if (format == 1) memset(blocks, 255, 8);
        if (format == 2) blocks[0] = blocks[1] = 255;
        blocks[offset + 1] = 0xF8;
        state.textures[0].format = formats[format]; state.textures[0].source_bytes = format ? 16 : 8;
        check("native DXT texture accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check_color("native DXT samples raw blocks without CPU expansion", color[9], 0xFFFF0000);
        blocks[offset] = 0x1F; blocks[offset + 1] = 0;
        check("native mutated DXT accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check_color("native DXT source mutation updates pixels", color[9], 0xFF0000FF);
    }
    memset(blocks, 0, sizeof blocks);
    for (format = 0; format < 6; format++) blocks[format * 128 + 1] = 0xF8;
    state.stage_program = 3; state.textures[0].format = 0xC;
    state.textures[0].source_bytes = sizeof blocks; state.textures[0].cube = 1; state.textures[0].face_stride = 128;
    state.textures[0].decode_face = gpu_decode_cube;
    state.textures[0].decode_context = blocks;
    for (vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].texture[0][0] = vertices[vertex].texture[0][1] = 0;
        vertices[vertex].texture[0][2] = -1;
    }
    check("native DXT cube accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("native DXT cube samples aligned raw face", color[9], 0xFFFF0000);
    blocks[5 * 128] = 0x1F; blocks[5 * 128 + 1] = 0;
    check("native mutated DXT cube accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("native DXT cube observes changed face", color[9], 0xFF0000FF);
    nv2a_gpu_invalidate();
}

static void test_gpu_vertex(void)
{
    uint32_t color[64] = {0}, valid[136] = {15,15,15,15};
    uint32_t program[136][4] = {
        {0, (3u << 21) | 0x1Bu, (2u << 26) | (0x1Bu << 2), (3u << 28) | 0xF800u},
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3)},
        {0, (1u << 21) | (9u << 9) | 0x1Bu, 2u << 26, 0xF800u | (9u << 3)},
        {0, (1u << 21) | (10u << 9) | 0x1Bu, 2u << 26, 0xF800u | (10u << 3) | 1u}
    };
    float constants[192][4] = {{2,2,0,0}};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[4] = {0};
    uint32_t vertex;
    state.color = (uint8_t *)color; state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_constants = constants;
    state.attribute_mask = (1u << 0) | (1u << 3);
    for (vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].attributes[0][3] = 1;
        vertices[vertex].attributes[3][0] = 0.5f; vertices[vertex].attributes[3][1] = 0.25f;
        vertices[vertex].attributes[3][2] = vertices[vertex].attributes[3][3] = 1;
    }
    vertices[1].attributes[0][0] = 4; vertices[2].attributes[0][1] = 4;
    check("native vertex MOV/ADD accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("native vertex constants and diffuse output", color_near(color[3 * 8 + 3], 0xFF8040FF) && color[9] == 0);
    nv2a_gpu_flush(); memset(color, 0, sizeof color);
    for (vertex = 0; vertex < 3; vertex++) vertices[vertex].attributes[3][1] = 0.5f;
    check("unchanged constants with changed vertices accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("reused constants still draw changed vertex color", color_near(color[3 * 8 + 3], 0xFF8080FF) && color[9] == 0);
    for (vertex = 0; vertex < 3; vertex++) vertices[vertex].attributes[3][1] = 0.25f;
    nv2a_gpu_invalidate(); memset(color, 0, sizeof color);
    constants[0][0] = constants[0][1] = 4;
    check("cached native vertex program accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("cached native vertex program observes constants", color_near(color[5 * 8 + 5], 0xFF8040FF) && color[3 * 8 + 3] == 0);
    nv2a_gpu_flush(); memset(color, 0, sizeof color);
    constants[0][0] = constants[0][1] = 2;
    check("restored native constants accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("constant mutation and restoration update geometry", color_near(color[3 * 8 + 3], 0xFF8040FF) && color[5 * 8 + 5] == 0);
    nv2a_gpu_invalidate();
    memset(color, 0, sizeof color); constants[0][0] = constants[0][1] = 2;
    for (vertex = 0; vertex < 4; vertex++) constants[1][vertex] = 0.5f;
    program[1][1] = (2u << 21) | (1u << 13) | (3u << 9) | 0x1Bu;
    program[1][2] = (2u << 26) | (0x1Bu << 17) | (3u << 11);
    check("mutated native vertex MUL program accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color_near("native vertex MUL and instruction cache invalidation", color[3 * 8 + 3], 0x80402080);
    nv2a_gpu_invalidate(); memset(color, 0, sizeof color);
    program[1][1] = (1u << 21) | (3u << 9) | 0x1Bu; program[1][2] = 2u << 26;
    for (vertex = 0; vertex < 3; vertex++) {
        memset(vertices[vertex].attributes[3], 0, sizeof vertices[vertex].attributes[3]);
        vertices[vertex].attributes[3][vertex] = 1; vertices[vertex].attributes[3][3] = 1;
    }
    state.flat_shading = 1;
    check("native flat-shaded vertex program accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("native flat shading uses final provoking vertex", color[3 * 8 + 3], 0xFF0000FF);
    nv2a_gpu_invalidate();
    {
        uint32_t indices[6] = {0,1,2,2,1,3};
        vertices[3] = vertices[1]; vertices[3].attributes[0][1] = 4;
        state.indices = indices; state.index_count = 6;
        memset(color, 0, sizeof color);
        check("native indexed quad accepted", nv2a_gpu_draw(&state, vertices, 4)); nv2a_gpu_sync();
        check("indexed flat shading preserves provoking vertices", color[3 * 8 + 3] == 0xFF0000FF && color[5 * 8 + 5] == 0xFF00FF00);
        nv2a_gpu_invalidate(); memset(color, 0, sizeof color); indices[5] = 0;
        check("mutated native indices accepted", nv2a_gpu_draw(&state, vertices, 4)); nv2a_gpu_sync();
        check("native indices mutation changes geometry", color[3 * 8 + 3] == 0xFFFF0000 && color[5 * 8 + 5] == 0);
        indices[5] = 4;
        check("native out-of-range vertex index rejected", !nv2a_gpu_draw(&state, vertices, 4));
        state.indices = NULL; state.index_count = 0;
        nv2a_gpu_invalidate();
    }
    {
        uint32_t state_program[136][4] = {{0, (1u << 21) | 0x1Bu, 2u << 26, 0x3001u}};
        float attributes[16][4] = {{9,8,7,6}};
        check("native masked state program accepted", nv2a_gpu_execute_state(state_program, valid, 0, attributes, constants));
        check("native state mask preserves untouched constants", constants[0][0] == 2 && constants[0][1] == 2 &&
              constants[0][2] == 7 && constants[0][3] == 6 && constants[1][0] == 0.5f);
    }
}

/* A skinned vertex far from the world's middle: its z and w are each rounded
 * by more than a thin limb is deep, yet the far side must stay behind the near
 * one (depth_row). Two walls 0.02 apart, 12 from a camera some 6400 out, seen
 * from eight places. */
static void test_gpu_depth_skinned(void)
{
    enum { kWidth = 640, kHeight = 480 };
    static uint32_t color[kWidth * kHeight], depth[kWidth * kHeight];
    static const float view[3][3] = {{0.8f, -0.36f, -0.48f}, {0, 0.8f, -0.6f}, {0.6f, 0.48f, 0.64f}};
    static const float corners[6][2] = {{-9,-7}, {9,-7}, {-9,7}, {-9,7}, {9,-7}, {9,7}};
    const uint32_t r12 = (12u << 28) | (1u << 26), constant_b = (0x1Bu << 17) | (3u << 11);
    uint32_t valid[136] = {15,15,15,15,15,15,15,15,15,15};
    uint32_t program[136][4] = {
        {0, (13u << 21) | (1u << 9) | 0x1Bu, 2u << 26, 0},                                         /* a0 = v1.x */
        {0, (3u << 21) | (150u << 13) | 0x1Bu, (2u << 26) | (0x1Bu << 2), (3u << 28) | (15u << 24) | 2u},   /* r0 = v0 + c[a0+150] */
        {0, (7u << 21) | (96u << 13) | 0x1Bu, (1u << 26) | constant_b, (8u << 24) | (12u << 20)},
        {0, (7u << 21) | (97u << 13) | 0x1Bu, (1u << 26) | constant_b, (4u << 24) | (12u << 20)},
        {0, (7u << 21) | (98u << 13) | 0x1Bu, (1u << 26) | constant_b, (2u << 24) | (12u << 20)},
        {0, (7u << 21) | (99u << 13) | 0x1Bu, (1u << 26) | constant_b, (1u << 24) | (12u << 20)},
        {0, (2u << 21) | (58u << 13) | 0x1Bu, r12 | constant_b, (14u << 24) | (12u << 20)},        /* r12.xyz *= c[58] */
        {0, 3u << 25, (0xFFu << 2) | 3u, (1u << 28) | (1u << 20) | (8u << 16)},                    /* r1.x = 1/r12.w */
        {0, (4u << 21) | (59u << 13) | 0x1Bu, r12 | (1u << 13) | (1u << 11) | (0x1Bu << 2), (3u << 28) | (14u << 24) | (12u << 20)},
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3) | 1u}
    };
    float constants[192][4] = {{0}};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[6] = {0};
    uint32_t trial, wall, vertex, row, axis, x, y, seen = 0, through = 0;
    int accepted = 1;
    state.color = (uint8_t *)color; state.depth = (uint8_t *)depth; state.depth_pitch = kWidth * 4; state.depth_format = 2;
    state.width = state.clip_width = kWidth; state.height = state.clip_height = kHeight;
    state.pitch = kWidth * 4; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.depth_enable = state.depth_mask = 1; state.depth_function = 0x203;
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_constants = constants;
    state.attribute_mask = (1u << 0) | (1u << 1) | (1u << 3);
    constants[58][0] = 320; constants[58][1] = -320; constants[58][2] = 16777215.0f;
    constants[59][0] = 320; constants[59][1] = 240;
    for (trial = 0; trial < 8; trial++) {
        const float at[3] = {5000.0f + trial * 0.37f, 301.0f - trial * 0.11f, -4000.0f + trial * 0.23f};
        for (row = 0; row < 3; row++) {
            float *to = constants[row == 2 ? 99 : 96 + row];
            to[3] = 0;
            for (axis = 0; axis < 3; axis++) { to[axis] = view[row][axis]; to[3] -= view[row][axis] * at[axis]; }
        }
        for (axis = 0; axis < 4; axis++) constants[98][axis] = 1.0000229f * constants[99][axis];
        constants[98][3] -= 0.0398f;
        for (axis = 0; axis < 3; axis++) constants[152][axis] = at[axis];
        memset(color, 0, sizeof color); memset(depth, 0xFF, sizeof depth);
        nv2a_gpu_invalidate();
        for (wall = 0; wall < 2; wall++) {
            for (vertex = 0; vertex < 6; vertex++) {
                float (*to)[4] = vertices[vertex].attributes;
                for (axis = 0; axis < 3; axis++)
                    to[0][axis] = corners[vertex][0] * view[0][axis] + corners[vertex][1] * view[1][axis] + (12 + wall * 0.02f) * view[2][axis];
                to[0][3] = 1; to[1][0] = 2;
                to[3][0] = (float)!wall; to[3][1] = (float)wall; to[3][2] = 0; to[3][3] = 1;
            }
            accepted = nv2a_gpu_draw(&state, vertices, 6) && accepted;
        }
        nv2a_gpu_sync();
        for (y = 80; y < 400; y += 16) for (x = 100; x < 540; x += 16) {
            uint32_t pixel_color = color[y * kWidth + x];
            seen += pixel_color == 0xFFFF0000; through += pixel_color == 0xFF00FF00;
        }
    }
    nv2a_gpu_invalidate();
    check("skinned walls accepted", accepted);
    printf("  skinned walls: near %u, far showing through %u\n", seen, through);
    check("a skinned far side stays behind its near one", seen == 8 * 20 * 28 && !through);
}

/* A decal the title draws without its fog takes the world's between the
 * marks, by the title's own sum (decal_fog): 1 - min(most, (length of the
 * unprojected x, y, z - start) / length). Walls square to the camera, seen at
 * the middle of the picture, where that is the distance along the view. */
static uint32_t fogged_decal(float away, int marked, int fog, uint32_t destination)
{
    enum { kWidth = 640, kHeight = 480 };
    static uint32_t color[kWidth * kHeight], depth[kWidth * kHeight];
    static const float corners[6][2] = {{-9,-7}, {9,-7}, {-9,7}, {-9,7}, {9,-7}, {9,7}};
    const uint32_t r12 = (12u << 28) | (1u << 26), constant_b = (0x1Bu << 17) | (3u << 11);
    uint32_t valid[136] = {15,15,15,15,15,15,15,15};
    uint32_t program[136][4] = {
        {0, (7u << 21) | (96u << 13) | 0x1Bu, (2u << 26) | constant_b, (8u << 24) | (12u << 20)},
        {0, (7u << 21) | (97u << 13) | 0x1Bu, (2u << 26) | constant_b, (4u << 24) | (12u << 20)},
        {0, (7u << 21) | (98u << 13) | 0x1Bu, (2u << 26) | constant_b, (2u << 24) | (12u << 20)},
        {0, (7u << 21) | (99u << 13) | 0x1Bu, (2u << 26) | constant_b, (1u << 24) | (12u << 20)},
        {0, (2u << 21) | (58u << 13) | 0x1Bu, r12 | constant_b, (14u << 24) | (12u << 20)},
        {0, 3u << 25, (0xFFu << 2) | 3u, (1u << 28) | (1u << 20) | (8u << 16)},
        {0, (4u << 21) | (59u << 13) | 0x1Bu, r12 | (1u << 13) | (1u << 11) | (0x1Bu << 2), (3u << 28) | (14u << 24) | (12u << 20)},
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3) | 1u}
    };
    float constants[192][4] = {{0}};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[6] = {0};
    uint32_t vertex, pass;
    int accepted = 1;
    state.color = (uint8_t *)color; state.depth = (uint8_t *)depth; state.depth_pitch = kWidth * 4; state.depth_format = 2;
    state.width = state.clip_width = kWidth; state.height = state.clip_height = kHeight;
    state.pitch = kWidth * 4; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.depth_enable = 1; state.depth_function = 0x203;
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_constants = constants;
    state.attribute_mask = (1u << 0) | (1u << 3);
    state.fog_mode = 0x2601; state.fog_parameters[0] = state.fog_parameters[1] = 1;
    state.combiners.fog_color[0] = 0; state.combiners.fog_color[1] = 0; state.combiners.fog_color[2] = 1; state.combiners.fog_color[3] = 1;
    constants[58][0] = 320; constants[58][1] = -320; constants[58][2] = 16777215.0f;
    constants[59][0] = 320.5f; constants[59][1] = 240.5f;
    constants[96][0] = constants[97][1] = constants[98][2] = constants[99][2] = 1;
    constants[98][3] = -0.01f;
    constants[181][0] = 10; constants[181][1] = 110; constants[181][2] = 0.75f; constants[181][3] = 0.01f;
    memset(color, 0, sizeof color); memset(depth, 0xFF, sizeof depth);
    nv2a_gpu_invalidate();
    for (pass = 0; pass < 2; pass++) {
        for (vertex = 0; vertex < 6; vertex++) {
            float (*to)[4] = vertices[vertex].attributes;
            to[0][0] = corners[vertex][0] * away * (pass ? 0.01f : 1); to[0][1] = corners[vertex][1] * away * (pass ? 0.01f : 1); to[0][2] = away + !pass; to[0][3] = 1;
            to[3][0] = (float)pass; to[3][1] = to[3][2] = 0; to[3][3] = 1;
        }
        state.depth_mask = !pass; state.blend_enable = pass;
        state.blend_source = 0x302; state.blend_destination = destination; state.blend_equation = 0x8006;
        state.fog_enable = !pass && fog;
        if (pass && marked) nv2a_gpu_host_marker(0x5EE00009u);
        accepted = nv2a_gpu_draw(&state, vertices, 6) && accepted;
        if (pass && marked) nv2a_gpu_host_marker(0x5EE0000Au);
    }
    nv2a_gpu_sync();
    check("decal in fog accepted", accepted);
    nv2a_gpu_flip(color, sizeof color, 0, kWidth * 4);
    nv2a_gpu_invalidate();
    return color[240 * kWidth + 320];
}

static void test_gpu_decal_fog(void)
{
    nv2a_gpu_set_fog_register(181);
    check_color_near("a decal before the fog starts", fogged_decal(5, 1, 1, 0x303), 0xFFFF0000);
    check_color_near("a decal halfway into the fog", fogged_decal(60, 1, 1, 0x303), 0xFF7F0080);
    check_color_near("a decal in the most of the fog", fogged_decal(300, 1, 1, 0x303), 0xFF4000BF);
    check_color_near("an added decal fades in the fog", fogged_decal(60, 1, 1, 1), 0xFF7F0000);
    check_color_near("an unmarked draw stays as it is", fogged_decal(60, 0, 1, 0x303), 0xFFFF0000);
    check_color_near("no fog in the world, none on its decals", fogged_decal(60, 1, 0, 0x303), 0xFFFF0000);
    nv2a_gpu_set_fog_register(-1);
    check_color_near("no fog register, no fog", fogged_decal(60, 1, 1, 0x303), 0xFFFF0000);
}

static void test_gpu_dot_textures(void)
{
    const uint32_t expected_texels[4] = {13,9,10,6};
    const uint32_t boundary_bytes[4] = {0,127,128,255};
    const uint32_t boundary_texels[4][4] = {{0,5,10,0},{15,15,0,0},{0,0,0,15},{0,0,15,15}};
    uint32_t color[64] = {0}, texels[16], swizzled[16];
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    state.color = (uint8_t *)color; state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.combiners.control = 1; state.combiners.rgb_input[0] = 0x0A200000; state.combiners.alpha_input[0] = 0x0000201A;
    state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0xC; state.combiners.final_input[1] = 0x1C80;
    for (uint32_t texel = 0; texel < 16; texel++) texels[texel] = 0xFF000000u | ((texel + 1) * 0x000B0703u);
    swizzle_grid(swizzled, texels);
    for (uint32_t stage = 2; stage < 4; stage++) {
        state.textures[stage].source = (const uint8_t *)swizzled; state.textures[stage].source_bytes = sizeof swizzled;
        state.textures[stage].width = state.textures[stage].height = 4; state.textures[stage].pitch = 16;
        state.textures[stage].format = 6; state.textures[stage].decode = gpu_decode_grid; state.textures[stage].decode_context = texels;
        state.textures[stage].address_u = state.textures[stage].address_v = 1;
    }
    for (uint32_t vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].position[3] = 1;
        vertices[vertex].texture[0][0] = 64.0f / 255; vertices[vertex].texture[0][1] = 192.0f / 255;
        vertices[vertex].texture[0][2] = 32.0f / 255;
        vertices[vertex].texture[1][0] = 1; vertices[vertex].texture[2][1] = 1;
    }
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    state.stage_program = 4u | (17u << 5) | (9u << 10);
    nv2a_gpu_invalidate();
    for (uint32_t mapping = 0; mapping < 4; mapping++) {
        state.shader_dot_mapping = mapping | (mapping << 4);
        check("native dot texture mapping accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check_color("native dot texture mapping selects distinct texel", color[9], texels[expected_texels[mapping]]);
        for (uint32_t sample = 0; sample < 4; sample++) {
            for (uint32_t vertex = 0; vertex < 3; vertex++) {
                vertices[vertex].texture[0][0] = boundary_bytes[sample] / 255.0f;
                vertices[vertex].texture[0][1] = boundary_bytes[sample] / 255.0f;
            }
            check("native dot texture byte boundary accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
            check_color("native dot mapping handles sign endpoints", color[9], texels[boundary_texels[mapping][sample]]);
        }
        for (uint32_t vertex = 0; vertex < 3; vertex++) {
            vertices[vertex].texture[0][0] = 64.0f / 255; vertices[vertex].texture[0][1] = 192.0f / 255;
        }
    }
    state.shader_dot_mapping = 0;
    for (uint32_t vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].texture[1][1] = 0.25f; vertices[vertex].texture[1][2] = 0.5f;
        vertices[vertex].texture[2][0] = -0.25f; vertices[vertex].texture[2][2] = 0.25f;
    }
    check("multicomponent dot coordinates accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("dot coordinates include weighted signed XYZ contributions", color[9], texels[10]);
    for (uint32_t vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].texture[1][1] = vertices[vertex].texture[1][2] = 0;
        vertices[vertex].texture[2][0] = vertices[vertex].texture[2][2] = 0;
    }
    state.combiners.rgb_input[0] = 0x0B200000; state.combiners.alpha_input[0] = 0x0000201B;
    for (uint32_t vertex = 0; vertex < 3; vertex++) vertices[vertex].texture[3][2] = 1;
    state.stage_program = 4u | (17u << 5) | (17u << 10) | (9u << 15);
    check("dot ST at stage three accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("stage three consumes stage two dot intermediate", color[9], texels[3]);
    state.shader_dot_mapping = 2u << 8;
    check("cached stage three dot mapping accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("stage three mapping uses independent high field", color[9], texels[7]);
    state.shader_dot_mapping = 0; state.stage_program = 4u | (17u << 5) | (9u << 10);
    for (uint32_t vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].texture[3][0] = 1; vertices[vertex].texture[3][2] = 0;
    }
    state.stage_program |= 9u << 15;
    check("chained dot texture stages accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("dot texture chain retains preceding dot value", color[9], texels[7]);
    state.shader_other_stage_input = 2u << 20;
    check("cached dot texture selector change accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("dot texture selector uses sampled stage output", color[9], texels[11]);
    state.shader_other_stage_input = 0; state.stage_program = 4u | (17u << 5) | (17u << 10);
    state.combiners.rgb_input[0] = 0x0A200000; state.combiners.alpha_input[0] = 0x0000201A;
    check("dot product zero output accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("dot product texture register is zero including alpha", color[9] == 0);
    state.stage_program = 4u | (17u << 5) | (9u << 10); state.shader_dot_mapping = 4;
    check("unresolved HILO dot mapping rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.shader_dot_mapping = 0; state.stage_program = 4u | (9u << 10);
    check("dot texture missing predecessor rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.stage_program = 4u | (9u << 5);
    check("dot texture invalid stage rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.stage_program = 17;
    check("dot product stage zero rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.stage_program = 4u | (17u << 15);
    check("dot product stage three rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.stage_program = 4u | (17u << 5) | (9u << 10); state.shader_other_stage_input = 2u << 16;
    check("dot texture self input rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.shader_other_stage_input = 0; state.textures[2].cube = 1;
    check("dot ST cube resource rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.textures[2].cube = 0; state.textures[2].linear = 1;
    check("dot ST linear resource rejected", !nv2a_gpu_draw(&state, vertices, 3));
    nv2a_gpu_invalidate();
}

static void test_gpu_dependent_textures(void)
{
    const float producer_coordinates[3][4] = {{0.125f,0.375f,0.625f,0.875f},
                                              {0.375f,0.625f,0.875f,0.125f},
                                              {0.625f,0.875f,0.125f,0.375f}};
    const uint32_t expected_texels[2][3] = {{3,4,9},{9,14,3}};
    uint32_t color[64] = {0}, texels[16], swizzled[16], producer_texel = 0xDF205F9F;
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    state.color = (uint8_t *)color; state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.combiners.control = 1; state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0xC; state.combiners.final_input[1] = 0x1C80;
    for (uint32_t texel = 0; texel < 16; texel++) texels[texel] = 0xFF000000u | ((texel + 1) * 0x00090703u);
    swizzle_grid(swizzled, texels);
    for (uint32_t stage = 0; stage < 4; stage++) {
        state.textures[stage].source = (const uint8_t *)swizzled; state.textures[stage].source_bytes = sizeof swizzled;
        state.textures[stage].width = state.textures[stage].height = 4; state.textures[stage].pitch = 16;
        state.textures[stage].format = 6; state.textures[stage].decode = gpu_decode_grid; state.textures[stage].decode_context = texels;
    }
    for (uint32_t vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].position[3] = 1;
        for (uint32_t stage = 0; stage < 3; stage++) memcpy(vertices[vertex].texture[stage], producer_coordinates[stage], sizeof producer_coordinates[stage]);
    }
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    nv2a_gpu_invalidate();
    for (uint32_t mode = 0; mode < 2; mode++) {
        for (uint32_t stage = 1; stage < 4; stage++) {
            state.stage_program = (15u + mode) << (stage * 5);
            for (uint32_t producer = 0; producer < stage; producer++) state.stage_program |= 4u << (producer * 5);
            state.combiners.rgb_input[0] = ((8u + stage) << 24) | 0x00200000;
            state.combiners.alpha_input[0] = 0x00002010u | (8u + stage);
            for (uint32_t vertex = 0; vertex < 3; vertex++) memset(vertices[vertex].texture[stage], 0, sizeof vertices[vertex].texture[stage]);
            for (uint32_t source_stage = 0; source_stage < stage; source_stage++) {
                state.shader_other_stage_input = stage == 1 ? 0xF000u : source_stage << (stage * 4 + 8);
                check("native dependent texture read accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
                check_color("dependent texture uses selected AR or GB channels", color[9], texels[expected_texels[mode][source_stage]]);
            }
            for (uint32_t vertex = 0; vertex < 3; vertex++) {
                if (stage < 3) memcpy(vertices[vertex].texture[stage], producer_coordinates[stage], sizeof producer_coordinates[stage]);
            }
        }
    }
    state.textures[0].source = (const uint8_t *)&producer_texel; state.textures[0].source_bytes = 4;
    state.textures[0].width = state.textures[0].height = 1; state.textures[0].pitch = 4;
    state.textures[0].decode = gpu_decode; state.textures[0].decode_context = &producer_texel;
    for (uint32_t vertex = 0; vertex < 3; vertex++) vertices[vertex].texture[0][3] = 1;
    state.stage_program = 1u | (16u << 5) | (15u << 10); state.shader_other_stage_input = 1u << 16;
    state.combiners.rgb_input[0] = 0x0A200000; state.combiners.alpha_input[0] = 0x0000201A;
    check("chained dependent texture reads accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("dependent reads consume sampled producer output", color[9], texels[7]);
    state.shader_other_stage_input = 0;
    check("cached dependent producer mutation accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("cached dependent shader observes producer mutation", color[9], texels[3]);
    state.shader_other_stage_input = 2u << 16;
    check("same-stage dependent input rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.shader_other_stage_input = 15u << 16;
    check("out-of-range dependent input rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.shader_other_stage_input = 0; state.textures[2].linear = 1;
    check("dependent linear texture rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.textures[2].linear = 0; state.textures[2].cube = 1;
    check("dependent cube texture rejected", !nv2a_gpu_draw(&state, vertices, 3));
    state.textures[2].cube = 0; state.stage_program = 15;
    check("dependent read in stage zero rejected", !nv2a_gpu_draw(&state, vertices, 3));
    nv2a_gpu_invalidate();
}

static void test_gpu_clip_planes(void)
{
    const float values[4] = {-1, -0.0f, 0, 1};
    uint32_t color[64], depth[64];
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    state.color = (uint8_t *)color; state.depth = (uint8_t *)depth;
    state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = state.depth_pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.depth_enable = state.depth_mask = 1; state.depth_format = 2; state.depth_function = 0x207;
    for (uint32_t vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].position[3] = 1; vertices[vertex].position[2] = 100;
        vertices[vertex].diffuse[0] = vertices[vertex].diffuse[3] = 1;
        for (uint32_t stage = 0; stage < 4; stage++)
            for (uint32_t component = 0; component < 4; component++) vertices[vertex].texture[stage][component] = 1;
    }
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    nv2a_gpu_invalidate();
    for (uint32_t stage = 0; stage < 4; stage++) {
        state.stage_program = 5u << (stage * 5);
        for (uint32_t component = 0; component < 4; component++) {
            for (uint32_t polarity = 0; polarity < 2; polarity++) {
                state.shader_clip_mode = polarity << (stage * 4 + component);
                for (uint32_t sample = 0; sample < 4; sample++) {
                    int discarded = polarity ? values[sample] >= 0 : values[sample] < 0;
                    for (uint32_t pixel_index = 0; pixel_index < 64; pixel_index++) {
                        color[pixel_index] = 0xFF123456; depth[pixel_index] = 0xFFFFFF5A;
                    }
                    for (uint32_t vertex = 0; vertex < 3; vertex++) vertices[vertex].texture[stage][component] = values[sample];
                    check("native clip-plane comparison accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
                    check("clip-plane comparison preserves or writes color", color[9] == (discarded ? 0xFF123456 : 0xFFFF0000));
                    check("clip-plane discard preserves depth and stencil", depth[9] == (discarded ? 0xFFFFFF5A : 0x0000645A));
                    nv2a_gpu_invalidate();
                }
            }
            for (uint32_t vertex = 0; vertex < 3; vertex++) vertices[vertex].texture[stage][component] = 1;
        }
    }
    state.stage_program = 5; state.shader_clip_mode = 0;
    for (uint32_t pixel_index = 0; pixel_index < 64; pixel_index++) {
        color[pixel_index] = 0xFF123456; depth[pixel_index] = 0xFFFFFF5A;
    }
    vertices[0].texture[0][0] = vertices[2].texture[0][0] = -1;
    check("interpolated clip plane accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("clip plane discards per fragment rather than per triangle", color[9] == 0xFF123456 && color[13] == 0xFFFF0000);
    check("interpolated clip plane preserves discarded depth", depth[9] == 0xFFFFFF5A && depth[13] == 0x0000645A);
    nv2a_gpu_invalidate();
    for (uint32_t vertex = 0; vertex < 3; vertex++) vertices[vertex].texture[0][0] = 1;
    state.combiners.control = 1; state.combiners.rgb_input[0] = 0x08200000;
    state.combiners.alpha_input[0] = 0x00002018;
    state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0xC; state.combiners.final_input[1] = 0x1C80;
    check("clip-plane output register accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("clip-plane output is zero including alpha", color[9] == 0);
    nv2a_gpu_invalidate();
}

static void test_gpu(void)
{
    uint32_t framebuffer[64] = {0}, texels[18] = {0xFF804020,0xFF202040};
    uint32_t depthbuffer[64];
    uint32_t resolved[64] = {0};
    uint16_t depth16[64];
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    uint32_t index;
    state.color = (uint8_t *)framebuffer;
    state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.stage_program = 1; state.combiners.control = 1;
    state.combiners.rgb_input[0] = 0x08040000; state.combiners.rgb_output[0] = 0xC00;
    state.combiners.alpha_input[0] = 0x00002014; state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0x0000000C; state.combiners.final_input[1] = 0x00001C80;
    for (index = 0; index < 2; index++) {
        state.textures[index].source = (const uint8_t *)&texels[index]; state.textures[index].source_bytes = 4;
        state.textures[index].width = state.textures[index].height = 1; state.textures[index].pitch = 4;
        state.textures[index].linear = 1; state.textures[index].decode = gpu_decode; state.textures[index].decode_context = &texels[index];
    }
    for (index = 0; index < 3; index++) {
        vertices[index].position[3] = 1; vertices[index].diffuse[0] = 0.5f; vertices[index].diffuse[1] = 0.25f;
        vertices[index].diffuse[2] = vertices[index].diffuse[3] = 1;
        vertices[index].texture[0][3] = vertices[index].texture[1][3] = 1;
    }
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    check("hardware textured triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware texture/diffuse pixel", framebuffer[9] == 0xFF401020);
    state.stage_program = 0x21; state.combiners.control = 2;
    state.combiners.rgb_input[1] = 0x0C090000; state.combiners.rgb_output[1] = 0xC00;
    state.combiners.alpha_input[1] = 0x0000201C; state.combiners.alpha_output[1] = 0xC00;
    check("hardware second combiner stage accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware two-stage pixel", framebuffer[9] == 0xFF080208);
    texels[0] = 0xFF202040;
    check("hardware mutated source accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware observes source mutation", framebuffer[9] == 0xFF020110);
    {
        uint32_t decode_before = gpu_decode_calls;
        state.textures[0].source_bytes = sizeof texels;
        check("expanded texture validation extent accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check("texture extent change invalidates cached resource", gpu_decode_calls == decode_before + 1);
        decode_before = gpu_decode_calls;
        check("unchanged full texture snapshot accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check("unchanged texture snapshot avoids redecoding", gpu_decode_calls == decode_before);
        texels[17] ^= 0x01000000u;
        check("texture tail mutation accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check("texture snapshot checks final source byte", gpu_decode_calls == decode_before + 1);
        decode_before = gpu_decode_calls; state.textures[0].pitch = 8;
        check("texture pitch mutation accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
        check("texture layout participates in cache identity", gpu_decode_calls == decode_before + 1);
        state.textures[0].pitch = 4; state.textures[0].source_bytes = 4;
    }
    state.alpha_enable = 1; state.alpha_function = 0x204; state.alpha_reference = 128;
    for (index = 0; index < 3; index++) vertices[index].diffuse[3] = 0.25f;
    check("hardware alpha-tested triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware alpha discard preserves color", framebuffer[9] == 0xFF020110);
    nv2a_gpu_invalidate();
    for (index = 0; index < 64; index++) framebuffer[index] = 0xFF000000;
    texels[0] = 0xFFFF0000;
    state.alpha_enable = 0; state.stage_program = 1; state.combiners.control = 1;
    state.blend_enable = 1; state.blend_source = 0x302; state.blend_destination = 0x303; state.blend_equation = 0x8006;
    for (index = 0; index < 3; index++) { vertices[index].diffuse[0] = 1; vertices[index].diffuse[3] = 0.5f; }
    check("hardware blended triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color_near("hardware source-alpha blend pixel", framebuffer[9], 0xBF800000);
    state.blend_enable = 0; state.color_mask = 0x01000001; texels[0] = 0xFF00FF00;
    check("hardware masked triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color_near("hardware channel mask preserves red and green", framebuffer[9] & 0x00FFFF00, 0x00800000);
    state.color_mask = 0x01010100; texels[0] = 0xFF0000FF;
    check("hardware blue-masked triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color_near("hardware channel mask preserves blue", framebuffer[9] & 0x00FFFFFF, 0);
    nv2a_gpu_invalidate();
    for (index = 0; index < 64; index++) { framebuffer[index] = 0xFF000000; depthbuffer[index] = 0xFFFFFF5A; }
    state.color_mask = 0x01010101; texels[0] = 0xFF804020;
    state.depth = (uint8_t *)depthbuffer; state.depth_pitch = 32; state.depth_format = 2;
    state.depth_enable = state.depth_mask = 1; state.depth_function = 0x201;
    for (index = 0; index < 3; index++) { vertices[index].position[2] = 100; vertices[index].diffuse[0] = 0.5f; vertices[index].diffuse[3] = 1; }
    check("hardware depth-tested triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    if (depthbuffer[9] != 0x0000645A) printf("hardware depth readback: %08X (expected 0000645A)\n", depthbuffer[9]);
    check("hardware Z24 write preserves stencil", depthbuffer[9] == 0x0000645A);
    check("hardware depth-tested color", framebuffer[9] == 0xFF401020);
    for (index = 0; index < 3; index++) { vertices[index].position[2] = 200; vertices[index].diffuse[0] = 1; }
    check("hardware occluded triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware occlusion preserves color and depth", framebuffer[9] == 0xFF401020 && depthbuffer[9] == 0x0000645A);
    state.alpha_enable = 1; state.alpha_function = 0x204; state.alpha_reference = 128;
    for (index = 0; index < 3; index++) { vertices[index].position[2] = 50; vertices[index].diffuse[3] = 0.25f; }
    check("hardware alpha-tested depth triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware alpha discard preserves depth", depthbuffer[9] == 0x0000645A && framebuffer[9] == 0xFF401020);
    state.alpha_enable = 0;
    check("hardware nearer triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware nearer depth updates color", (framebuffer[9] & 0x00FFFFFF) == 0x00801020);
    if ((framebuffer[9] & 0x00FFFFFF) != 0x00801020) printf("hardware nearer triangle color: %08X depth %08X\n", framebuffer[9], depthbuffer[9]);
    state.alpha_enable = state.depth_enable = 0;
    state.combiners.rgb_input[0] = 0x08200000; state.combiners.alpha_input[0] = 0x00002018;
    check("hardware resolve source draw accepted", nv2a_gpu_draw(&state, vertices, 3));
    state.color = (uint8_t *)resolved;
    state.textures[0].source = (const uint8_t *)framebuffer; state.textures[0].source_bytes = sizeof framebuffer;
    state.textures[0].width = state.textures[0].height = 8; state.textures[0].pitch = 32; state.textures[0].format = 0x12;
    state.textures[0].decode_context = framebuffer;
    check("hardware resident render-target resolve accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware resolve reads GPU result rather than stale host pixels", resolved[9] == 0xFF804020);
    nv2a_gpu_flush();
    for (index = 0; index < 64; index++) framebuffer[index] = 0xFF204080;
    resolved[63] = 0xFFABCDEF;
    check("retained resolve observes CPU source pixels", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("retained resolve refreshes source SRV and target pixels", resolved[9] == 0xFF204080 && resolved[63] == 0xFFABCDEF);
    nv2a_gpu_flush();
    for (index = 0; index < 3; index++) {
        vertices[index].texture[0][0] = 3.5f; vertices[index].texture[0][1] = 2.5f;
    }
    framebuffer[19] = 0xFF112233;
    check("single-texel resident source mutation accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("boxed color refresh samples changed nonzero texel", resolved[9] == 0xFF112233 && resolved[63] == 0xFFABCDEF);
    nv2a_gpu_flush(); framebuffer[19] = 0xFF204080;
    check("resident source restoration accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("updated upload snapshot observes restoration", resolved[9] == 0xFF204080 && resolved[63] == 0xFFABCDEF);
    nv2a_gpu_flush();
    framebuffer[10] = 0xFF556677; framebuffer[35] = 0xFF99AABB;
    for (index = 0; index < 3; index++) {
        vertices[index].texture[0][0] = 2.5f; vertices[index].texture[0][1] = 1.5f;
    }
    check("multirow resident source mutation accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("boxed color refresh samples first changed row", resolved[9] == 0xFF556677);
    nv2a_gpu_flush();
    for (index = 0; index < 3; index++) {
        vertices[index].texture[0][0] = 3.5f; vertices[index].texture[0][1] = 4.5f;
    }
    check("unchanged resident source reuse accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("boxed upload preserves source pitch and final changed row", resolved[9] == 0xFF99AABB && resolved[63] == 0xFFABCDEF);
    nv2a_gpu_flush(); framebuffer[10] = framebuffer[35] = 0xFF204080;
    check("multirow resident source restoration accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("multirow upload snapshot observes restoration", resolved[9] == 0xFF204080);
    for (index = 0; index < 3; index++) vertices[index].texture[0][0] = vertices[index].texture[0][1] = 0;
    state.color = (uint8_t *)framebuffer;
    nv2a_gpu_flush(); framebuffer[0] = 0xFF334455;
    check("draw reading its own target accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("draw reading its own target samples a copy from before it", framebuffer[9], 0xFF334455);
    nv2a_gpu_invalidate();
    state.textures[0].source = (const uint8_t *)texels; state.textures[0].source_bytes = 4;
    state.textures[0].width = state.textures[0].height = 1; state.textures[0].pitch = 4; state.textures[0].decode_context = texels;
    state.depth_enable = 1; state.depth_format = 1; state.depth_pitch = 16; state.depth = (uint8_t *)depth16;
    for (index = 0; index < 64; index++) depth16[index] = 65535;
    for (index = 0; index < 3; index++) vertices[index].position[2] = 100;
    check("hardware Z16 triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware Z16 guest depth write", depth16[9] == 100);
    nv2a_gpu_invalidate();
    for (index = 0; index < 64; index++) depth16[index] = 65535;
    for (index = 0; index < 3; index++) vertices[index].position[2] = 100.75f;
    check("hardware fractional Z16 triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware Z16 truncates guest fractional depth", depth16[9] == 100);
    nv2a_gpu_invalidate();
    for (index = 0; index < 64; index++) depthbuffer[index] = 0xFFFFFF5A;
    state.depth_format = 2; state.depth_pitch = 32; state.depth = (uint8_t *)depthbuffer; state.control0 = 0x10000;
    for (index = 0; index < 3; index++) { vertices[index].position[3] = 100; vertices[index].position[2] = 500; }
    check("hardware W-depth triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    if (depthbuffer[9] != 0x0000645A) printf("hardware W-depth readback: %08X (expected 0000645A)\n", depthbuffer[9]);
    check("hardware W-depth uses reciprocal clip W rather than Z", depthbuffer[9] == 0x0000645A);
    for (index = 0; index < 3; index++) vertices[index].position[3] = 200;
    check("hardware W-depth occluded triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware W-depth rejection preserves guest depth", depthbuffer[9] == 0x0000645A);
    nv2a_gpu_invalidate();
    for (index = 0; index < 64; index++) depthbuffer[index] = 0xFFFFFF5A;
    vertices[0].position[3] = 100; vertices[1].position[3] = 200; vertices[2].position[3] = 400;
    check("hardware varying W-depth triangle accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check("hardware W-depth matches integer harmonic interpolation", depthbuffer[9] == 0x0000825A);
    nv2a_gpu_invalidate();
}

/* Enhanced shadows end at the level's own surfaces. A light straight above,
 * a creature at height 2 over a floor at 0, another floor at -8 below it and
 * a ceiling at 10. The light's s, t, r and q for a point of the world are
 * c144..c147, as in the title's terrain programs. */
static float shadow_light[4][4];

static void shadow_light_at(float height, float near_plane, float far_plane)
{
    double a = 65535.0 * far_plane / (far_plane - near_plane), zoom = 10.0 * height;
    memset(shadow_light, 0, sizeof shadow_light);
    shadow_light[0][0] = shadow_light[1][2] = (float)zoom;
    shadow_light[0][1] = shadow_light[1][1] = -1024;
    shadow_light[0][3] = shadow_light[1][3] = (float)(1024.0 * height - 4 * zoom);
    shadow_light[2][1] = (float)-a; shadow_light[2][3] = (float)(a * height - a * near_plane);
    shadow_light[3][1] = -1; shadow_light[3][3] = height;
}

static void shadow_place(float x, float y, float z, float out[4])
{
    int row;
    for (row = 0; row < 4; row++)
        out[row] = shadow_light[row][0] * x + shadow_light[row][1] * y + shadow_light[row][2] * z + shadow_light[row][3];
}

static float shadow_cast_aside;   /* how far along x the caster is moved */

static void shadow_cast(uint8_t *map)
{
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[6] = {0};
    static const float corners[6][2] = {{3,3},{5,3},{3,5},{3,5},{5,3},{5,5}};
    uint32_t vertex;
    state.depth = map; state.width = state.height = state.clip_width = state.clip_height = 2048;
    state.depth_pitch = state.pitch = 4096; state.bytes_per_pixel = 2;
    state.depth_format = 1; state.depth_enable = state.depth_mask = 1; state.depth_function = 0x207;
    for (vertex = 0; vertex < 6; vertex++) {
        float place[4];
        shadow_place(corners[vertex][0] + shadow_cast_aside, 2, corners[vertex][1], place);
        vertices[vertex].position[0] = place[0] / place[3];
        vertices[vertex].position[1] = place[1] / place[3];
        vertices[vertex].position[2] = place[2] / place[3];
        vertices[vertex].position[3] = 1;
    }
    check("shadow map draw accepted", nv2a_gpu_draw(&state, vertices, 6));
}

/* The colour of a surface at a place in the world: white lit, black in shadow. */
static uint32_t shadow_receive(uint8_t *map, uint32_t stage, float x, float y, float z)
{
    static uint32_t color[64];
    uint32_t valid[136] = {15,15,15};
    uint32_t program[136][4] = {
        {0, (3u << 21) | 0x1Bu, (2u << 26) | (0x1Bu << 2), (3u << 28) | 0xF800u},
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3)},
        {0, (1u << 21) | ((9u + stage) << 9) | 0x1Bu, 2u << 26, 0xF800u | ((9u + stage) << 3) | 1u}
    };
    float constants[192][4] = {{0}};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    Nv2aGpuTexture *texture = &state.textures[stage];
    uint32_t vertex, component;
    memcpy(constants[144], shadow_light, sizeof shadow_light);
    state.color = (uint8_t *)color; state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_constants = constants;
    state.attribute_mask = (1u << 0) | (1u << 3) | (1u << (9 + stage));
    state.stage_program = 2u << (stage * 5);
    state.combiners.control = 1;
    state.combiners.rgb_input[0] = ((8u + stage) << 24) | 0x00040000u; state.combiners.alpha_input[0] = 0x00002014;
    state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0x0000000C; state.combiners.final_input[1] = 0x00001C80;
    texture->source = map; texture->source_bytes = 4096 * 2048; texture->width = texture->height = 2048;
    texture->pitch = 4096; texture->format = 0x30; texture->linear = 1; texture->address_u = texture->address_v = texture->address_w = 3;
    texture->filter = 0x02022000; texture->shadow = 1; texture->shadow_func = 4;
    for (vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].attributes[0][3] = 1;
        for (component = 0; component < 4; component++) vertices[vertex].attributes[3][component] = 1;
        shadow_place(x, y, z, vertices[vertex].attributes[9 + stage]);
    }
    vertices[1].attributes[0][0] = 16; vertices[2].attributes[0][1] = 16;
    check("shadow receiver accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    return color[3 * 8 + 3];
}

/* The same for a surface whose four textures leave no stage for the shadow
 * map (a shiny floor: two for the shine, the light map in stage 3): the
 * renderer finds the place in the map from the screen's. A camera above or
 * below, not square to the surface, sees the place at pixel 3, 3. */
static uint32_t shadow_shiny(float x, float y, float z, int from_below)
{
    static uint32_t color[64], depth[64], white[16];
    static const float corners[3][2] = {{-60,-60}, {60,-60}, {0,80}};
    const float along = 20, view[3][3] = {{4, 0.5f, 0.3f}, {0.2f, 1.0f, 4}, {0.1f, from_below ? 1.0f : -1.0f, 0.05f}};
    uint32_t valid[136] = {15,15,15};
    uint32_t program[136][4] = {
        {0, (1u << 21) | (96u << 13) | 0x1Bu, 3u << 26, 0xF800u | (4u << 3)},   /* reads the projection, as the title's do */
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3)},
        {0, (3u << 21) | 0x1Bu, (2u << 26) | (0x1Bu << 2), (3u << 28) | 0xF800u | 1u}
    };
    float constants[192][4] = {{0}};
    const float place[3] = {x, y, z}, middle[3] = {-along / 8, along / 8, along};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    uint32_t vertex, stage, row, axis;
    for (row = 0; row < 3; row++) {
        float *to = constants[row == 2 ? 99 : 96 + row];
        to[3] = middle[row];
        for (axis = 0; axis < 3; axis++) { to[axis] = view[row][axis]; to[3] -= view[row][axis] * place[axis]; }
        constants[100 + row][row] = 1;
    }
    constants[58][0] = 4; constants[58][1] = -4; constants[59][0] = constants[59][1] = 4;
    memset(white, 0xFF, sizeof white); memset(depth, 0xFF, sizeof depth); memset(color, 0, sizeof color);
    state.color = (uint8_t *)color; state.depth = (uint8_t *)depth; state.depth_pitch = 32; state.depth_format = 2;
    state.depth_enable = state.depth_mask = 1; state.depth_function = 0x207;
    state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_constants = constants;
    state.attribute_mask = (1u << 0) | (1u << 3);
    state.stage_program = 0x8421;
    state.combiners.control = 2;
    state.combiners.rgb_input[0] = 0xCB204420; state.combiners.rgb_output[0] = 0xD00;   /* r1 = t3 + (2 v0 - 1) */
    state.combiners.rgb_input[1] = 0xCD200000; state.combiners.rgb_output[1] = 0x0C0;
    state.combiners.alpha_input[1] = 0x00002014; state.combiners.alpha_output[1] = 0xC00;
    state.combiners.final_input[0] = 0x0000000C; state.combiners.final_input[1] = 0x00001C80;
    for (stage = 0; stage < 4; stage++) {
        Nv2aGpuTexture *texture = &state.textures[stage];
        texture->decode = gpu_decode; texture->decode_context = white; texture->source = (uint8_t *)white; texture->source_bytes = sizeof white; texture->width = texture->height = 4;
        texture->pitch = 16; texture->format = 0x12; texture->linear = 1; texture->filter = 0x02022000;
        texture->address_u = texture->address_v = texture->address_w = 3;
    }
    for (vertex = 0; vertex < 3; vertex++) {
        float at[3] = {x + corners[vertex][0], y, z + corners[vertex][1]}, seen[3];
        for (row = 0; row < 3; row++) {
            const float *from = constants[row == 2 ? 99 : 96 + row];
            seen[row] = from[0] * at[0] + from[1] * at[1] + from[2] * at[2] + from[3];
        }
        /* The program doubles its input, all but w. */
        vertices[vertex].attributes[0][0] = (4 * seen[0] / seen[2] + 4) / 2;
        vertices[vertex].attributes[0][1] = (4 - 4 * seen[1] / seen[2]) / 2;
        vertices[vertex].attributes[0][3] = seen[2];
        vertices[vertex].attributes[3][0] = vertices[vertex].attributes[3][1] = vertices[vertex].attributes[3][2] = 0.5f;
        vertices[vertex].attributes[3][3] = 1;
    }
    check("shiny surface accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    return color[3 * 8 + 3];
}

/* A face with the shadow map in stage 3 and one corner at `from`, seen at a
 * place `share` of the way from its far side to that corner. The far side's
 * two corners are turned from the light where asked: the title's programs
 * give those a place in the map of 0, 0, 0, 0. */
static uint32_t shadow_face(uint8_t *map, const float from[3], const float at[3], float share, int turned, int placed)
{
    static uint32_t color[64], depth[64];
    const float view[3][3] = {{4, 0.5f, 0.3f}, {0.2f, 1.0f, 4}, {0.1f, -1.0f, 0.05f}}, middle[3] = {-2.5f, 2.5f, 20};
    /* A placed thing's place in the world: turned a quarter, half as large
     * again and moved. The renderer has the projection from its own. */
    static const float thing[3][4] = {{0,0,1.5f,7}, {0,1.5f,0,-3}, {-1.5f,0,0,11}};
    const float beyond = share / (1 - share);
    const uint32_t stage = placed ? 2 : 3;
    float seen_by[3][4];
    uint32_t valid[136] = {15,15,15,15};
    uint32_t program[136][4] = {
        {0, (1u << 21) | (96u << 13) | 0x1Bu, 3u << 26, 0xF800u | (4u << 3)},
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3)},
        {0, (1u << 21) | ((9u + stage) << 9) | 0x1Bu, 2u << 26, 0xF800u | ((9u + stage) << 3)},
        {0, (3u << 21) | 0x1Bu, (2u << 26) | (0x1Bu << 2), (3u << 28) | 0xF800u | 1u}
    };
    float constants[192][4] = {{0}};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    Nv2aGpuTexture *texture = &state.textures[stage];
    uint32_t vertex, row, axis;
    for (row = 0; row < 3; row++) {
        float *to = constants[row == 2 ? 99 : 96 + row], *by = seen_by[row];
        by[3] = middle[row];
        for (axis = 0; axis < 3; axis++) { by[axis] = view[row][axis]; by[3] -= view[row][axis] * at[axis]; }
        if (placed) {
            for (axis = 0; axis < 4; axis++)
                to[axis] = by[0] * thing[0][axis] + by[1] * thing[1][axis] + by[2] * thing[2][axis] + (axis == 3 ? by[3] : 0);
            memcpy(constants[100 + row], thing[row], sizeof thing[row]);
        } else {
            memcpy(to, by, sizeof seen_by[row]);
            constants[100 + row][row] = 1;
        }
    }
    constants[58][0] = 4; constants[58][1] = -4; constants[59][0] = constants[59][1] = 4;
    memcpy(constants[144], shadow_light, sizeof shadow_light);
    memset(depth, 0xFF, sizeof depth); memset(color, 0, sizeof color);
    state.color = (uint8_t *)color; state.depth = (uint8_t *)depth; state.depth_pitch = 32; state.depth_format = 2;
    state.depth_enable = state.depth_mask = 1; state.depth_function = 0x207;
    state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_constants = constants;
    state.attribute_mask = (1u << 0) | (1u << 3) | (1u << (9 + stage));
    state.stage_program = 2u << (stage * 5);
    state.combiners.control = 1;
    state.combiners.rgb_input[0] = ((8u + stage) << 24) | 0x00040000u; state.combiners.alpha_input[0] = 0x00002014;
    state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0x0000000C; state.combiners.final_input[1] = 0x00001C80;
    texture->source = map; texture->source_bytes = 4096 * 2048; texture->width = texture->height = 2048;
    texture->pitch = 4096; texture->format = 0x30; texture->linear = 1; texture->address_u = texture->address_v = texture->address_w = 3;
    texture->filter = 0x02022000; texture->shadow = 1; texture->shadow_func = 4;
    for (vertex = 0; vertex < 3; vertex++) {
        float corner[3], seen[3];
        memcpy(corner, from, sizeof corner);
        if (vertex) {
            for (axis = 0; axis < 3; axis++) corner[axis] = at[axis] + beyond * (at[axis] - from[axis]);
            corner[2] += vertex == 1 ? -30 : 30;
        }
        for (row = 0; row < 3; row++) {
            const float *by = seen_by[row];
            seen[row] = by[0] * corner[0] + by[1] * corner[1] + by[2] * corner[2] + by[3];
        }
        vertices[vertex].attributes[0][0] = 4 * seen[0] / seen[2] + 4;
        vertices[vertex].attributes[0][1] = 4 - 4 * seen[1] / seen[2];
        vertices[vertex].attributes[0][3] = seen[2];
        for (axis = 0; axis < 4; axis++) vertices[vertex].attributes[3][axis] = 1;
        if (!vertex || !turned) shadow_place(corner[0], corner[1], corner[2], vertices[vertex].attributes[9 + stage]);
    }
    check("face accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    return color[3 * 8 + 3];
}

static int near_grey(uint32_t color, uint32_t grey)
{
    int shift;
    for (shift = 0; shift < 24; shift += 8)
        if (abs((int)((color >> shift) & 255) - (int)grey) > 2) return 0;
    return 1;
}

static void test_gpu_shadow_level(float height, float near_plane)
{
    static const float heights[3] = {10, 0, -8};
    static const float corners[6][2] = {{-10,-10},{18,-10},{-10,18},{-10,18},{18,-10},{18,18}};
    const uint32_t lit = 0xFFFFFFFF, dark = 0xFF000000;
    float level[18][3];
    uint32_t vertex;
    uint8_t *map = malloc(4096 * 2048);
    if (!map) { check("shadow map memory", 0); return; }
    shadow_light_at(height, near_plane, height + 400);
    memset(map, 0xFF, 4096 * 2048);
    for (vertex = 0; vertex < 18; vertex++) {
        level[vertex][0] = corners[vertex % 6][0]; level[vertex][1] = heights[vertex / 6]; level[vertex][2] = corners[vertex % 6][1];
    }
    nv2a_gpu_set_shadow_mode(1);
    shadow_cast(map);
    shadow_receive(map, 3, 4, 0, 4);   /* known as a shadow map from here: float depth */
    shadow_cast(map);
    check_color("shadow on the floor under its caster", shadow_receive(map, 3, 4, 0, 4), dark);
    check_color("no shadow beside it", shadow_receive(map, 3, 7, 0, 4), lit);
    check_color("nor on what is a little above it", shadow_receive(map, 3, 4, 5, 4), lit);
    check_color("without the level, the shadow goes on through the floor", shadow_receive(map, 3, 4, -8, 4), dark);
    nv2a_gpu_set_shadow_level(level[0], 18);
    check_color("with the level, still a shadow on the floor under its caster", shadow_receive(map, 3, 4, 0, 4), dark);
    check_color("and at the shadow's edge", shadow_receive(map, 3, 4.9f, 0, 4.9f), dark);
    check_color("and none on the floor below", shadow_receive(map, 3, 4, -8, 4), lit);
    check_color("nor on the ceiling above", shadow_receive(map, 3, 4, 10, 4), lit);
    check_color("a placed thing on the floor below is lit too", shadow_receive(map, 2, 4, -7, 4), lit);
    check_color("a placed thing under the caster is not", shadow_receive(map, 2, 4, 0.5f, 4), dark);
    {
        /* A shiny surface has the other's shadow at half the light, all over. */
        static const float floors[4] = {0, -8, 10, 0.5f};
        int step, wrong = 0, shaded = 0;
        for (step = 0; step < 120; step++) {
            float x = 2.05f + 0.31f * (step % 13), z = 2.1f + 0.29f * (step / 4 % 12), y = floors[step % 4];
            uint32_t other = shadow_receive(map, 3, x, y, z), shiny = shadow_shiny(x, y, z, 0);
            if (other != lit && other != dark) continue;   /* on its edge */
            shaded += other == dark;
            if (!near_grey(shiny, other == dark ? 128 : 255) && ++wrong < 4)
                printf("  shiny at %g %g %g: %08X, other %08X\n", x, y, z, shiny, other);
        }
        check("a shiny surface takes the same shadows", !wrong && shaded >= 10);
        check("half the light in it", near_grey(shadow_shiny(4, 0, 4, 0), 128));
        check("none on one turned from the light", near_grey(shadow_shiny(4, 0, 4, 1), 255));
        nv2a_gpu_set_shadow_mode(0);
        check("nor with the console's shadows", near_grey(shadow_shiny(4, 0, 4, 0), 255));
        nv2a_gpu_set_shadow_mode(1);
    }
    {
        /* A face partly turned from the light. The place of what is left of
         * its map coordinates is always the lit corner's: a shadow there was
         * drawn out along the face, one elsewhere on it was lost. */
        static const float in_shadow[3] = {4, 0, 4}, beside[3] = {14, 0, 4}, away[3] = {-6, 0, 4};
        check("a face turned to the light has no shadow beside the caster's", near_grey(shadow_face(map, in_shadow, beside, 0.8f, 0, 0), 255));
        check("and its shadow in place", near_grey(shadow_face(map, away, in_shadow, 0.8f, 0, 0), 0));
        check("a face partly turned away does not draw its shadow out", near_grey(shadow_face(map, in_shadow, beside, 0.8f, 1, 0), 255));
        check("nor where little of it is turned to the light", near_grey(shadow_face(map, in_shadow, beside, 0.2f, 1, 0), 255));
        check("and has it in place, fading as it turns", near_grey(shadow_face(map, away, in_shadow, 0.8f, 1, 0), 51));
        check("gone where it is turned away", near_grey(shadow_face(map, away, in_shadow, 0.02f, 1, 0), 250));
        /* The light runs down a wall: no bands of the map's texels on it. */
        static const float under[3] = {4.4f, 0.3f, 4}, up_wall[3] = {4.5f, 9, 4}, up_ramp[3] = {14, 10, 4};
        check("a slope has its whole shadow", near_grey(shadow_face(map, up_ramp, under, 0.8f, 0, 0), 0));
        check("a wall the light runs along has none", near_grey(shadow_face(map, up_wall, under, 0.8f, 0, 0), 255));
        /* Things placed in the level: a pillar's side turned from the light,
         * right under the top its caster stands on. */
        static const float below[3] = {4, -0.9f, 4}, up_side[3] = {3.64f, 8.1f, 4}, above[3] = {4, 0.5f, 4}, up_back[3] = {3.64f, 9.5f, 4};
        check("a placed thing's far side has no shadow from its top", near_grey(shadow_face(map, up_side, below, 0.8f, 0, 1), 255));
        check("its dark side keeps its own", near_grey(shadow_face(map, up_back, above, 0.8f, 0, 1), 0));
        check("a placed slope has its whole shadow", near_grey(shadow_face(map, up_ramp, under, 0.8f, 0, 1), 0));
        check("a placed wall the light runs along has none", near_grey(shadow_face(map, up_wall, under, 0.8f, 0, 1), 255));
    }
    nv2a_gpu_set_shadow_level(NULL, 0);
    check_color("a level taken away", shadow_receive(map, 3, 4, -8, 4), dark);
    nv2a_gpu_set_shadow_mode(1);
    nv2a_gpu_invalidate();
}

/* The same map four times finer, as the title's Enhanced shadows have it, and
 * near the player finer again (near_shadow, nv2a_gpu.cpp): a frame clears the
 * map, casts into it and looks at a floor, from which the next frame knows
 * where the player is. A shadow's edge is soft and in the same place with
 * both maps, and all else as it was. */
static uint32_t shadow_frame(uint8_t *map, float x, float z, int player, int shiny)
{
    static uint32_t picture[64];
    static const float away[3] = {-6, 0, 4}, far_off[3] = {-6, 0, -6};
    Nv2aGpuDraw state = {0};
    float at[3] = {x, 0, z};
    uint32_t color;
    nv2a_gpu_flip(picture, sizeof picture, 0, 32);
    state.depth = map; state.width = state.height = state.clip_width = state.clip_height = 2048;
    state.depth_pitch = state.pitch = 4096; state.bytes_per_pixel = 2;
    state.depth_format = 1; state.depth_enable = state.depth_mask = 1; state.depth_function = 0x207;
    check("shadow map cleared", nv2a_gpu_clear(&state, 1, 0, 0xFFFF) == 1);
    shadow_cast(map);
    if (player) shadow_face(map, away, at, 0.8f, 0, 0);
    color = shadow_face(map, far_off, at, 0.8f, 0, 0);
    return shiny ? shadow_shiny(x, 0, z, 0) : color;
}

static void test_gpu_shadow_near(void)
{
    static const float level[6][3] = {{-10,0,-10},{18,0,-10},{-10,0,18},{-10,0,18},{18,0,-10},{18,0,18}};
    uint8_t *map = malloc(4096 * 2048);
    int step, wrong = 0, steps = 0, between = 0, last = 0;
    if (!map) { check("near shadow map memory", 0); return; }
    shadow_light_at(1005, 251, 1405);
    memset(map, 0xFF, 4096 * 2048);
    nv2a_gpu_set_shadow_mode(1); nv2a_gpu_set_shadow_scale(4);
    nv2a_gpu_set_shadow_level(level[0], 6);
    shadow_frame(map, 4, 4, 1, 0); shadow_frame(map, 4, 4, 1, 0); shadow_frame(map, 4, 4, 1, 0);
    check("near map: dark under the caster", near_grey(shadow_frame(map, 4, 4, 1, 0), 0));
    check("near map: lit beside it", near_grey(shadow_frame(map, 6, 4, 1, 0), 255));
    check("near map: half the light on a shiny floor", near_grey(shadow_frame(map, 4, 4, 1, 1), 128));
    check("near map: a shiny floor lit beside it", near_grey(shadow_frame(map, 6, 4, 1, 1), 255));
    /* The caster drawn back from over the place, its edge across it a
     * fiftieth of the 2048 map's texel, 0.1 units, at a time. */
    for (step = 0; step < 24; step++) {
        int grey;
        shadow_cast_aside = 0.024f - 0.002f * step;
        grey = (int)(shadow_frame(map, 5, 4, 1, 0) & 255);
        if (step && grey < last - 2) wrong++;
        between += grey > 8 && grey < 247;
        last = grey; steps += grey > 127;
    }
    printf("near shadow edge: %d of 24 steps past the middle, %d in it, %d back\n", steps, between, wrong);
    check("a shadow's edge only gets lighter outwards", !wrong && last > 247);
    check("and softly", between >= 2);
    shadow_cast_aside = 0;
    nv2a_gpu_set_shadow_level(NULL, 0);
    nv2a_gpu_set_shadow_scale(1);
    shadow_frame(map, 4, 4, 0, 0);
    nv2a_gpu_invalidate();
    /* `map` stays: a flip may still write to it. */
}

/* Particles behind a waterfall (see_through, nv2a_gpu.cpp). The title draws
 * the falls, then a cloud of puffs; the marks around each let the renderer
 * blend a puff behind the falls as if it had come before them. So the marked
 * picture, falls first, must be the unmarked one with the puffs first -- also
 * for many puffs over one another, which once added up to a solid cloud. */
static uint32_t see_color[64], see_depth[64];

static int see_volume(void *context, uint32_t level, uint32_t x, uint32_t y, uint32_t z, uint32_t *color)
{
    (void)context; (void)level; (void)x; (void)y; (void)z;
    *color = 0xFFFFFFFF;
    return 1;
}

static void see_draw(float w, float red, float green, float blue, float alpha, uint32_t source, uint32_t destination)
{
    static uint32_t white = 0xFFFFFFFF;
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    uint32_t index;
    state.color = (uint8_t *)see_color; state.depth = (uint8_t *)see_depth;
    state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = state.depth_pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.depth_format = 2; state.depth_enable = 1; state.depth_function = 0x207;
    state.blend_enable = source != 0; state.blend_source = source; state.blend_destination = destination;
    state.blend_equation = 0x8006;
    state.stage_program = 1u | (2u << 15); state.combiners.control = 1;
    state.combiners.rgb_input[0] = 0x08040000; state.combiners.rgb_output[0] = 0xC00;
    state.combiners.alpha_input[0] = 0x00002014; state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0x0000000C; state.combiners.final_input[1] = 0x00001C80;
    for (index = 0; index < 4; index += 3) {
        Nv2aGpuTexture *texture = &state.textures[index];
        texture->source = (const uint8_t *)&white; texture->source_bytes = 4; texture->pitch = 4;
        texture->width = texture->height = 1; texture->linear = index == 0;
        texture->decode = gpu_decode; texture->decode_context = &white;
        if (index == 3) { texture->depth = 1; texture->format = 0x06; texture->decode_volume = see_volume; }
    }
    for (index = 0; index < 3; index++) {
        vertices[index].position[2] = 100; vertices[index].position[3] = w;
        vertices[index].diffuse[0] = red; vertices[index].diffuse[1] = green;
        vertices[index].diffuse[2] = blue; vertices[index].diffuse[3] = alpha;
        vertices[index].texture[0][3] = vertices[index].texture[3][3] = 1;
    }
    vertices[1].position[0] = 16; vertices[2].position[1] = 16;
    check("see-through draw accepted", nv2a_gpu_draw(&state, vertices, 3));
}

static void see_falls(void)
{
    see_draw(20, 0.80f, 0.85f, 0.90f, 0.45f, 0x302, 0x303);
    see_draw(18, 0.60f, 0.65f, 0.70f, 0.40f, 0x302, 0x303);
}

static void see_puffs(float w, uint32_t kind)
{
    uint32_t count = kind == 3 ? 1 : kind == 1 ? 6 : 30;
    while (count--) {
        if (kind == 0) see_draw(w, 0.45f, 0.30f, 0.15f, 0.30f, 0x302, 0x303);
        else if (kind == 1) see_draw(w, 0.45f, 0.30f, 0.15f, 0.25f, 0x302, 1);
        else if (kind == 2) see_draw(w, 0.135f, 0.090f, 0.045f, 0.30f, 1, 0x303);
        else see_draw(w, 0.45f, 0.30f, 0.15f, 1, 0, 0);
    }
}

static uint32_t see_picture(int marked, int puffs_first, float w, uint32_t kind)
{
    uint32_t index;
    nv2a_gpu_invalidate();
    for (index = 0; index < 64; index++) { see_color[index] = 0xFF305070; see_depth[index] = 0xFFFFFF00; }
    if (puffs_first) see_puffs(w, kind);
    if (marked) nv2a_gpu_host_marker(0x5EE00001u);
    see_falls();
    if (marked) { nv2a_gpu_host_marker(0x5EE00002u); nv2a_gpu_host_marker(0x5EE00003u); }
    if (!puffs_first) see_puffs(w, kind);
    if (marked) nv2a_gpu_host_marker(0x5EE00004u);
    nv2a_gpu_sync();
    return see_color[9];
}

static void test_gpu_see_through(void)
{
    static const char *const kinds[] = {"smoke", "sparks", "smoke times its alpha", "a solid piece"};
    uint32_t kind;
    for (kind = 0; kind < 4; kind++) {
        uint32_t behind = see_picture(1, 0, 60, kind), first = see_picture(0, 1, 60, kind);
        uint32_t before = see_picture(1, 0, 6, kind), last = see_picture(0, 0, 6, kind);
        int shift, near_enough = 1;
        /* Each blend rounds to a whole step. */
        for (shift = 0; shift < 24; shift += 8)
            if (abs((int)((behind >> shift) & 255u) - (int)((first >> shift) & 255u)) > 4) near_enough = 0;
        printf("see-through, %s: behind the falls %08X, drawn before them %08X; in front %08X, unmarked %08X\n",
               kinds[kind], behind, first, before, last);
        check("particles behind the falls as if drawn before them", near_enough);
        check_color_near("particles in front of the falls as they were", before, last);
    }
}

/* Ambient occlusion (occlusion_draw, nv2a_gpu.cpp): a floor a unit below the
 * camera meets a wall four away and two high, the sky over it. Where the title
 * marks its solid world done the corner darkens; what is open does not, nor
 * the sky at the wall's edge, nor anything without the mark or the option. */
static uint32_t corner_color[640 * 480], corner_depth[640 * 480];

/* `water` (0 none) draws a sheet at that height instead, as the title does its
 * water (test_gpu_water); a red wall for it to mirror. */
static int corner_red_wall;

static void corner_draw_part(float half, float middle, float water)
{
    static const float solid[12][3] = {
        {-9,-1,1}, {9,-1,1}, {-9,-1,4}, {-9,-1,4}, {9,-1,1}, {9,-1,4},
        {-9,-1,4}, {9,-1,4}, {-9,2,4}, {-9,2,4}, {9,-1,4}, {9,2,4}};
    static const uint32_t texel = 0x80406040;
    const float sheet[6][3] = {{-9,water,1}, {9,water,1}, {-9,water,4}, {-9,water,4}, {9,water,1}, {9,water,4}};
    const float (*faces)[3] = water ? sheet : solid;
    const uint32_t count = water ? 6 : 12;
    uint32_t valid[136] = {15,15,15};
    uint32_t program[136][4] = {
        {0, (1u << 21) | (96u << 13) | 0x1Bu, 3u << 26, 0xF800u | (4u << 3)},   /* reads the projection, as the title's do */
        {0, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, 0xF800u | (3u << 3)},
        {0, (1u << 21) | 0x1Bu, 2u << 26, 0xF800u | 1u}
    };
    float constants[192][4] = {{0}};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[12] = {0};
    uint32_t vertex, component;
    constants[96][0] = 1; constants[97][1] = 4 / 3.0f;
    constants[98][2] = 1; constants[98][3] = -0.1f; constants[99][2] = 1;
    constants[58][0] = 320; constants[58][1] = -half; constants[58][2] = 16777215.0f;
    constants[59][0] = 320; constants[59][1] = middle;
    state.color = (uint8_t *)corner_color; state.depth = (uint8_t *)corner_depth;
    state.width = state.clip_width = 640; state.height = state.clip_height = 480;
    state.pitch = state.depth_pitch = 640 * 4; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.depth_format = 2; state.depth_enable = state.depth_mask = 1; state.depth_function = 0x203;
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_constants = constants;
    state.attribute_mask = (1u << 0) | (1u << 3);
    state.combiners.control = 1;
    state.combiners.rgb_input[0] = 0x00002004; state.combiners.rgb_output[0] = 0xC00;
    state.combiners.alpha_input[0] = 0x00002014; state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0x0000000C; state.combiners.final_input[1] = 0x00001C80;
    if (water) {
        state.stage_program = 0x1821;
        for (vertex = 0; vertex < 3; vertex++) {
            Nv2aGpuTexture *texture = &state.textures[vertex];
            texture->source = (const uint8_t *)&texel; texture->source_bytes = 4;
            texture->width = texture->height = 1; texture->pitch = 4; texture->linear = 1;
            texture->format = vertex == 1 ? 0x28 : 0x12;
            texture->decode = gpu_decode; texture->decode_context = (void *)&texel;
        }
        for (vertex = 0; vertex < 3; vertex++) constants[100 + vertex][vertex] = 1;
        state.depth_mask = 0;
        state.blend_enable = 1; state.blend_source = 0x302; state.blend_destination = 0x303; state.blend_equation = 0x8006;
    }
    for (vertex = 0; vertex < count; vertex++) {
        const float *at = faces[vertex];
        float *to = vertices[vertex].attributes[0];
        to[0] = 320 + 320 * at[0] / at[2];
        to[1] = middle - half * 4 / 3 * at[1] / at[2];
        to[2] = 16777215.0f * (1 - 0.1f / at[2]);
        to[3] = at[2];
        for (component = 0; component < 4; component++)
            vertices[vertex].attributes[3][component] =
                (water ? component == 3 ? 128 : 100 : corner_red_wall && vertex >= 6 && component % 3 ? 40 : 200) / 255.0f;
    }
    check("corner accepted", nv2a_gpu_draw(&state, vertices, count));
}

static void corner_draw(float half, float middle) { corner_draw_part(half, middle, 0); }

static uint32_t corner_at(uint32_t x, uint32_t y) { return corner_color[y * 640 + x]; }

static void corner_clear(void)
{
    uint32_t index;
    nv2a_gpu_invalidate();
    for (index = 0; index < 640 * 480; index++) { corner_color[index] = 0xFF305070; corner_depth[index] = 0xFFFFFF00; }
}

static void test_gpu_ambient_occlusion(void)
{
    const uint32_t plain = 0xC8C8C8C8, sky = 0xFF305070;
    uint32_t level, x, last = 200;
    for (level = 0; level < 5; level++) {
        int marked = level < 4;
        uint32_t wall, ground;
        nv2a_gpu_set_ambient_occlusion(marked ? (int)level : 3);
        corner_clear();
        corner_draw(240, 240);
        if (marked) nv2a_gpu_host_marker(0x5EE00008u);
        nv2a_gpu_sync();
        wall = corner_at(320, 314); ground = corner_at(320, 326);
        printf("ambient occlusion %s%u: wall %08X, floor %08X by the corner, open wall %08X, open floor %08X, sky %08X\n",
               marked ? "" : "unmarked, ", marked ? level : 3, wall, ground, corner_at(320, 150), corner_at(320, 440), corner_at(320, 70));
        if (!marked || !level) {
            int same = 1;
            uint32_t y;
            for (y = 90; y < 470; y++) if (corner_at(200, y) != plain) same = 0;
            check(marked ? "ambient occlusion off changes nothing" : "nor does it without the title's mark", same);
            continue;
        }
        check("the corner is darker the stronger it is", (wall & 255) + 5 < last && (wall & 255) > 60);
        check("on the floor as on the wall", abs((int)(ground & 255) - (int)(wall & 255)) < 30);
        check("in grey, the alpha as it was", (wall >> 24) == 0xC8 && ((wall >> 8) & 255) == (wall & 255));
        check_color_near("the open wall as it was", corner_at(320, 150), plain);
        check_color_near("the open floor too", corner_at(320, 440), plain);
        for (x = 40; x < 600; x += 7)
            if (corner_at(x, 76) != sky || corner_at(x, 78) != sky) break;
        check("and the sky at the wall's edge", x >= 600);
        last = wall & 255;
    }
    /* Two views, one over the other (split screen): only the marked one's. */
    nv2a_gpu_set_ambient_occlusion(3);
    corner_clear();
    corner_draw(120, 360);
    corner_draw(120, 120);
    nv2a_gpu_host_marker(0x5EE00008u);
    nv2a_gpu_sync();
    printf("ambient occlusion, split screen: %08X above, %08X below\n", corner_at(320, 157), corner_at(320, 397));
    check("the marked view's corner is darker", (corner_at(320, 157) & 255) < 190);
    check_color("the other view's is not", corner_at(320, 397), plain);
    nv2a_gpu_set_ambient_occlusion(0);
    nv2a_gpu_invalidate();
}

/* Better water (water_scene, nv2a_gpu.cpp): a sheet over the corner's floor,
 * drawn as the title draws its own. Off, that is all it is; realistic, the red
 * wall is mirrored in it; a sheet behind it, though drawn after, changes
 * nothing; and with its ripples stopped (the game paused) it keeps still. */
static void test_gpu_water(void)
{
    uint32_t style, sheets, x, seen[3][2] = {{0}}, still[2][16];
    corner_red_wall = 1;
    for (style = 0; style < 4; style++) {
        nv2a_gpu_set_water((int)(style % 3));      /* and off again */
        for (sheets = 1; sheets < 3; sheets++) {
            int tries;
            uint32_t wall, floor_under;
            /* Its shaders may be made on the side: until they are, the title's own. */
            for (tries = 0; tries < 200; tries++) {
                nv2a_gpu_flip(corner_color, sizeof corner_color, 0, 640 * 4);
                corner_clear();
                corner_draw(240, 240);
                corner_draw_part(240, 240, -0.6f);
                if (sheets == 2 && style % 3) corner_draw_part(240, 240, -0.8f);
                nv2a_gpu_sync();
                if (style % 3 != 2 ? tries >= 25 : tries >= 25 && ((corner_at(320, 330) >> 16) & 255) > (corner_at(320, 330) & 255) + 15) break;
                Sleep(20);
            }
            wall = corner_at(320, 150); floor_under = corner_at(320, 330);
            if (style < 3) seen[style][sheets - 1] = floor_under;
            for (x = 0; x < 16; x++) still[sheets - 1][x] = corner_at(60 + x * 34, 330 + x * 6);
            printf("water %u, %u sheet(s): %08X on the floor, wall %08X\n", style, sheets, floor_under, wall);
            check_color("water: the wall above it as it was", wall, 0xC8C82828);
            if (style % 3 == 0) check_color_near("water off: blended as the title does", floor_under & 0xFFFFFF, 0x969696);
        }
        if (style % 3) {
            int same = 1;
            for (x = 0; x < 16; x++) if (still[0][x] != still[1][x]) same = 0;
            check("water: a sheet behind changes nothing, nor does time stopped", same);
        }
    }
    check("enhanced water is not the title's", seen[1][0] != seen[0][0]);
    check("nor does it mirror the wall", ((seen[1][0] >> 16) & 255) < (seen[1][0] & 255) + 8);
    check("realistic water does", ((seen[2][0] >> 16) & 255) > (seen[2][0] & 255) + 15);
    /* Two views, one over the other (split screen): each mirrors its own. */
    nv2a_gpu_set_water(2);
    nv2a_gpu_flip(corner_color, sizeof corner_color, 0, 640 * 4);
    corner_clear();
    corner_draw(120, 360); corner_draw_part(120, 360, -0.6f);
    corner_draw(120, 120); corner_draw_part(120, 120, -0.6f);
    nv2a_gpu_sync();
    printf("water, split screen: %08X above, %08X below\n", corner_at(320, 165), corner_at(320, 405));
    check("both views' water mirrors the wall", ((corner_at(320, 165) >> 16) & 255) > (corner_at(320, 165) & 255) + 15 &&
          ((corner_at(320, 405) >> 16) & 255) > (corner_at(320, 405) & 255) + 15);
    /* From under it: enhanced, the sky and the wall show through; realistic, at so
     * low an angle nothing does, and what is mirrored overhead is the floor,
     * further off the foot of the wall. */
    for (style = 1; style < 3; style++) {
        nv2a_gpu_set_water((int)style);
        nv2a_gpu_flip(corner_color, sizeof corner_color, 0, 640 * 4);
        corner_clear();
        corner_draw(240, 240);
        corner_draw_part(240, 240, 0.6f);
        nv2a_gpu_sync();
        seen[style][0] = corner_at(320, 58); seen[style][1] = corner_at(320, 170);
        printf("water %u, from below: %08X overhead, %08X further off, wall %08X\n", style, seen[style][0], seen[style][1], corner_at(320, 230));
        check_color("water from below: the wall under it as it was", corner_at(320, 230), 0xC8C82828);
    }
    check("enhanced, from below: the sky shows through", (seen[1][0] & 255) > ((seen[1][0] >> 16) & 255) + 20);
    check("and the wall further off", ((seen[1][1] >> 16) & 255) > (seen[1][1] & 255) + 30);
    check("realistic: the floor is mirrored overhead", abs((int)((seen[2][0] >> 16) & 255) - (int)(seen[2][0] & 255)) < 15 && (seen[2][0] & 255) > 130);
    check("realistic: the wall's foot further off", ((seen[2][1] >> 16) & 255) > (seen[2][1] & 255) + 30);
    nv2a_gpu_set_water(0);
    corner_red_wall = 0;
    nv2a_gpu_invalidate();
}

/* The player's image files (nv2a_gpu_set_texture_files): drawn once read, at
 * their own size and levels, for as long as the texture's bytes are those the
 * file is for. */
static void put_dds(const char *path)
{
    /* 32-bit, 16x16 and four levels: green, blue, white and red. */
    static const uint32_t colors[4] = {0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF, 0xFFFF0000};
    uint32_t header[32] = {0}, level, index;
    FILE *file = fopen(path, "wb");
    if (!file) { check("test file written", 0); return; }
    header[0] = 0x20534444; header[1] = 124; header[3] = header[4] = 16; header[7] = 4;
    header[19] = 32; header[20] = 0x41; header[22] = 32;
    header[23] = 0xFF0000; header[24] = 0xFF00; header[25] = 0xFF; header[26] = 0xFF000000;
    fwrite(header, 4, 32, file);
    for (level = 0; level < 4; level++)
        for (index = 0; index < 256u >> 2 * level; index++) fwrite(&colors[level], 4, 1, file);
    fclose(file);
}

static void test_gpu_texture_files(void)
{
    uint32_t color[64] = {0}, decoded = 0xFFFF00FF, vertex, wait;
    uint8_t block[8] = {0, 0xF8};
    uint64_t hashes[2];
    const char *paths[2] = {"texture_file_test.dds", "texture_file_missing.png"};
    Nv2aGpuDraw state = {0};
    Nv2aGpuVertex vertices[3] = {0};
    state.color = (uint8_t *)color; state.width = state.height = state.clip_width = state.clip_height = 8;
    state.pitch = 32; state.bytes_per_pixel = 4; state.color_mask = 0x01010101;
    state.stage_program = 1; state.combiners.control = 1;
    state.combiners.rgb_input[0] = 0x08200000; state.combiners.alpha_input[0] = 0x00002018;
    state.combiners.rgb_output[0] = state.combiners.alpha_output[0] = 0xC00;
    state.combiners.final_input[0] = 0xC; state.combiners.final_input[1] = 0x1C80;
    state.textures[0].source = block; state.textures[0].source_bytes = 8; state.textures[0].format = 0xC;
    state.textures[0].width = state.textures[0].height = 4; state.textures[0].address_u = state.textures[0].address_v = 1;
    state.textures[0].filter = 0x02020000;     /* linear, and no levels: the title's has one */
    state.textures[0].decode = gpu_decode; state.textures[0].decode_context = &decoded;
    for (vertex = 0; vertex < 3; vertex++) {
        vertices[vertex].position[3] = vertices[vertex].texture[0][3] = 1;
        vertices[vertex].texture[0][0] = vertices[vertex].texture[0][1] = 0.5f;
    }
    vertices[1].position[0] = 8; vertices[2].position[1] = 8;
    put_dds(paths[0]);
    hashes[0] = nv2a_gpu_texture_hash(block, 8);
    block[0] = 0x1F; block[1] = 0;
    hashes[1] = nv2a_gpu_texture_hash(block, 8);
    block[0] = 0; block[1] = 0xF8;
    check("texture without a file accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("the title's own texture", color[9], 0xFFFF0000);
    nv2a_gpu_set_texture_files(hashes, paths, 2);
    nv2a_gpu_flip(color, sizeof color, 0, 32);
    check("texture with a file accepted", nv2a_gpu_draw(&state, vertices, 3)); nv2a_gpu_sync();
    check_color("the title's own until the file is read", color[9], 0xFFFF0000);
    for (wait = 0; wait < 500 && nv2a_gpu_texture_files_loading(); wait++) { Sleep(10); nv2a_gpu_flip(color, sizeof color, 0, 32); }
    check("the file is read", wait < 500);
    nv2a_gpu_draw(&state, vertices, 3); nv2a_gpu_sync();
    check_color("the file's picture", color[9], 0xFF00FF00);
    /* Its texels at one, two and four to a pixel: the title's own are at a
     * quarter of that, one level, which is the last the file's may go to. */
    for (wait = 1; wait <= 8; wait *= 2) {
        static const uint32_t expected[9] = {0, 0xFF00FF00, 0xFF0000FF, 0, 0xFFFFFFFF, 0, 0, 0, 0xFFFFFFFF};
        vertices[0].texture[0][0] = vertices[0].texture[0][1] = vertices[1].texture[0][1] = vertices[2].texture[0][0] = 0;
        vertices[1].texture[0][0] = vertices[2].texture[0][1] = wait * 0.5f;
        nv2a_gpu_draw(&state, vertices, 3); nv2a_gpu_sync();
        check_color("the file's level for the distance", color[9], expected[wait]);
    }
    vertices[0].texture[0][0] = vertices[0].texture[0][1] = vertices[1].texture[0][0] = vertices[1].texture[0][1] =
        vertices[2].texture[0][0] = vertices[2].texture[0][1] = 0.5f;
    /* Other bytes at the same address: that texture, whose file is not there. */
    block[0] = 0x1F; block[1] = 0;
    nv2a_gpu_flip(color, sizeof color, 0, 32);
    nv2a_gpu_draw(&state, vertices, 3); nv2a_gpu_sync();
    check_color("another texture in its place", color[9], 0xFF0000FF);
    for (wait = 0; wait < 500 && nv2a_gpu_texture_files_loading(); wait++) { Sleep(10); nv2a_gpu_flip(color, sizeof color, 0, 32); }
    nv2a_gpu_draw(&state, vertices, 3); nv2a_gpu_sync();
    check_color("a file that cannot be read changes nothing", color[9], 0xFF0000FF);
    block[0] = 0; block[1] = 0xF8;
    nv2a_gpu_flip(color, sizeof color, 0, 32);
    nv2a_gpu_draw(&state, vertices, 3); nv2a_gpu_sync();
    check_color("and the first back again", color[9], 0xFF00FF00);
    nv2a_gpu_set_texture_files(NULL, NULL, 0);
    nv2a_gpu_flip(color, sizeof color, 0, 32);
    nv2a_gpu_draw(&state, vertices, 3); nv2a_gpu_sync();
    check_color("the title's own with the files off", color[9], 0xFFFF0000);
    remove(paths[0]);
    nv2a_gpu_invalidate();
}

int main(void)
{
    TestVertex *vertices;
    const uint32_t attributes[] = {0, 3, 9, 10};
    uint32_t index, attribute;
    /* The same on every run and machine: the tests compare single pixels
     * right after a draw, so a guest pixel must be one pixel (not the
     * monitor's scale), and each draw must wait for its shaders and pipeline,
     * where the game leaves it out or draws it with a stand-in until they are
     * compiled. RECOMP_RENDERER chooses the renderer, as in a game. */
    _putenv_s("RECOMP_RENDER_SCALE", "1");
    _putenv_s("RECOMP_SHADER_ASYNC", "0");
    _putenv_s("RECOMP_SHADER_CACHE", "0");
    _putenv_s("RECOMP_DEPTH_PUBLISH", "1");
    _putenv_s("RECOMP_PB_EXEC", "1");
    if (!map_memory()) { printf("FAIL: no address space for guest memory\n"); return 1; }
    vertices = (TestVertex *)((uint8_t *)memory + 0x4000);
    check("DMA resolves harness memory",
          xbox_DmaPhysicalPointer(0x1000, 4) == (uint8_t *)memory + 0x1000);
    check("DMA rejects out-of-bounds span",
          xbox_DmaPhysicalPointer(MEMORY_BYTES - 1, 4) == NULL);
    check("DMA rejects overflowing address",
          xbox_DmaPhysicalPointer(UINT64_MAX, 4) == NULL);
    check("register aperture resolves DMA registers",
          xbox_Nv2aRegisterPointer(0x800040, 8) == nv2a_registers + 0x800040 / 4);
    check("register aperture rejects unaligned address",
          xbox_Nv2aRegisterPointer(1, 4) == NULL);
    check("register aperture rejects out-of-bounds span",
          xbox_Nv2aRegisterPointer(sizeof nv2a_registers - 4, 8) == NULL);
    if (getenv("NV2A_GPU_DEPTH_ONLY")) {
        _putenv_s("RECOMP_GPU_EXPERIMENTAL_DEPTH", "1");
        check("minimal D3D11 device", nv2a_gpu_available());
        test_gpu_depth_minimal();
        printf("nv2a_shader_depth: %s\n", failures ? "FAILED" : "ALL PASS");
        return failures ? 1 : 0;
    }
    _putenv_s("RECOMP_GPU_EXPERIMENTAL_DEPTH", "1");
    check("D3D11 device initialization", nv2a_gpu_available());
    check("hardware shader compilation", nv2a_gpu_compile());
    test_gpu_vertex();
    test_gpu_depth_skinned();
    test_gpu_decal_fog();
    test_gpu_cube();
    test_gpu_dxt();
    test_gpu_clip_planes();
    test_gpu_dependent_textures();
    test_gpu_dot_textures();
    test_gpu();
    test_gpu_depth_minimal();
    test_gpu_scissor_coverage();
    test_gpu_shadow_level(100, 0.1f);
    test_gpu_shadow_level(1005, 0.1f);    /* the title's farthest light seen */
    test_gpu_shadow_level(1005, 251);
    test_gpu_shadow_near();
    test_gpu_see_through();
    test_gpu_ambient_occlusion();
    test_gpu_water();
    test_gpu_texture_files();
    _putenv_s("RECOMP_FB_DUMP", "");
    _putenv_s("RECOMP_TEX_DUMP", "");
    _putenv_s("RECOMP_RASTER_TEST", "");
    test_pushbuffer_packets();
    test_invalid_pushbuffer_packets();
    surface_setup();
    method(0x1D90, 0xFF000000);
    method(0x1D8C, 0xFFFFFF00);
    method(0x1D94, 0xF3);
    method(0x037C, 0x1D01);
    for (attribute = 0; attribute < 4; attribute++) {
        method(0x1720 + attributes[attribute] * 4, 0x4000 + attribute * 16);
        method(0x1760 + attributes[attribute] * 4, (sizeof(TestVertex) << 8) | 0x42);
    }
    for (index = 0; index < 4; index++) {
        vertices[index].position[3] = 1;
        vertices[index].diffuse[0] = 0.5f;
        vertices[index].diffuse[1] = 0.25f;
        vertices[index].diffuse[2] = vertices[index].diffuse[3] = 1;
        vertices[index].texture0[3] = vertices[index].texture1[3] = 1;
    }
    vertices[1].position[0] = 8;
    vertices[2].position[1] = 8;
    upload_program();
    bind_texture(0, 0x3000, 0xFF804020);
    method(0x1E60, 1);
    method(0x1E70, 1);
    method(0x0AC0, 0x08040000);
    method(0x0260, 0x00002014);
    method(0x1E40, 0xC00);
    method(0x0AA0, 0xC00);
    method(0x0288, 0x0000000C);
    method(0x028C, 0x00001C80);
    draw(5, 3);
    check_color("uploaded vertex program translates geometry", pixel(1, 1), 0xFF000000);
    check_color("guest combiner computes lit pixel", pixel(3, 3), 0xFF401020);
    bind_texture(1, 0x3010, 0xFF202040);
    method(0x1E70, 0x21);
    method(0x0AC0, 0x08090000);
    draw(5, 3);
    check_color("second guest texture sampled", pixel(3, 3), 0xFF100808);
    method(0x1E70, 1);
    method(0x0AC0, 0x08040000);
    method(0x030C, 1);
    method(0x0354, 0x0201);
    method(0x035C, 1);
    for (index = 0; index < 3; index++) vertices[index].position[2] = 100;
    draw(5, 3);
    check("depth written to guest surface", (memory[0x2000 / 4 + 3 * 8 + 3] >> 8) == 100);
    for (index = 0; index < 3; index++) {
        vertices[index].position[2] = 200;
        vertices[index].diffuse[0] = 1;
    }
    draw(5, 3);
    check_color("occluded geometry does not overwrite color", pixel(3, 3), 0xFF401020);
    method(0x0300, 1);
    method(0x033C, 0x0204);
    method(0x0340, 128);
    for (index = 0; index < 3; index++) {
        vertices[index].position[2] = 50;
        vertices[index].diffuse[3] = 0.25f;
    }
    draw(5, 3);
    check("alpha discard preserves depth", (memory[0x2000 / 4 + 3 * 8 + 3] >> 8) == 100);
    check_color("alpha discard preserves color", pixel(3, 3), 0xFF401020);
    method(0x0300, 0);
    method(0x030C, 0);
    method(0x1D94, 0xF0);
    method(0x0304, 1);
    method(0x0344, 0x0302);
    method(0x0348, 0x0303);
    method(0x0350, 0x8006);
    method(0x0AC0, 0x08200000);
    method(0x1EA4, 0);
    float_method(0x0B80, 0); float_method(0x0B84, 0);
    memory[0x3000 / 4] = 0xFFFF0000;
    for (index = 0; index < 4; index++) vertices[index].diffuse[3] = 0.5f;
    vertices[2].position[0] = 8;
    vertices[3].position[1] = 8;
    draw(8, 4);
    check_color_near("shared edge blended only once", pixel(3, 3), 0xBF800000);
    method(0x1D94, 0xF0);
    vertices[1].position[3] = -1;
    draw(8, 4);
    /* The corner with W -1 is behind the eye. What is left of its triangle in
     * front lies across the edge it shares with the other one, over all of it:
     * blended twice there, and nothing on the corner's own side. */
    check_color_near("triangle with a corner behind the eye keeps its neighbor", pixel(3, 5), 0x9FBF0000);
    check_color("nothing drawn on the side of a corner behind the eye", pixel(5, 3), 0xFF000000);
    vertices[1].position[3] = 1;
    method(0x0304, 0);
    method(0x1D94, 0xF0);
    for (index = 0; index < 3; index++) vertices[index].diffuse[3] = 1;
    vertices[2].position[0] = 0;
    method(0x1E9C, 0);
    method(0x0B00, 0);
    method(0x0B04, (3u << 21) | (59u << 13) | 0x1Bu);
    method(0x0B08, (2u << 26) | (0x1Bu << 2));
    method(0x0B0C, (3u << 28) | 0xF800u);
    float_method(0x0A20, 2); float_method(0x0A24, 2);
    float_method(0x0A28, 0); float_method(0x0A2C, 0);
    draw(5, 3);
    check_color("viewport methods alias shader constants: outside", pixel(1, 1), 0xFF000000);
    check_color("viewport methods alias shader constants", pixel(3, 3), 0xFFFF0000);
    method(0x1D94, 0xF0);
    method(0x1E9C, 0);
    method(0x0B00, 0);
    method(0x0B04, (3u << 21) | 0x1Bu);
    method(0x0B08, (2u << 26) | (0x1Bu << 2));
    method(0x0B0C, (3u << 28) | 0xF800u);
    float_method(0x0680, 4); float_method(0x0684, 4);
    float_method(0x0688, 0); float_method(0x068C, 0);
    draw(5, 3);
    check("matrix methods alias shader constants", pixel(3, 3) == 0xFF000000 && pixel(5, 5) == 0xFFFF0000);
    method(0x1D94, 0xF0);
    method(0x1E9C, 130);
    method(0x0B00, 0);
    method(0x0B04, (1u << 21) | 0x1Bu);
    method(0x0B08, 2u << 26);
    method(0x0B0C, 0xF001u);
    float_method(0x1E80, 2); float_method(0x1E84, 2);
    float_method(0x1E88, 0); float_method(0x1E8C, 0);
    method(0x1E90, 130);
    draw(5, 3);
    check("state shader writes shared constants", pixel(1, 1) == 0xFF000000 && pixel(3, 3) == 0xFFFF0000);
    method(0x1D94, 0xF0);
    method(0x1E94, 4);
    for (index = 0; index < 16; index++)
        float_method(0x0680 + index * 4, index == 0 || index == 5 ? 80.0f : index == 10 || index == 15 ? 1.0f : 0.0f);
    vertices[1].position[0] = 0.1f;
    vertices[2].position[1] = 0.1f;
    draw(5, 3);
    check("fixed-function object vertices use composite transform", pixel(1, 1) == 0xFF000000 && pixel(3, 3) == 0xFFFF0000);
    method(0x176C, 2);
    method(0x194C, 0xFF804020);
    method(0x0AC0, 0x08040000);
    memory[0x3000 / 4] = 0xFFFFFFFF;
    draw(5, 3);
    check_color("immediate byte color uses hardware channel order", pixel(3, 3), 0xFF204080);
    memory[0x1000 / 4 + 48] = 0x12345678;
    method(0x020C, 24u | (32u << 16));
    method(0x1D94, 0xF0);
    draw(5, 3);
    check("surface format is independent of clip-to-pitch ratio", memory[0x1000 / 4 + 3 * 6 + 3] == 0xFF204080);
    check("narrow render target preserves following memory", memory[0x1000 / 4 + 48] == 0x12345678);
    method(0x020C, 32u | (32u << 16));
    {
        for (index = 0; index < 6; index++) memory[0x6000 / 4 + index * 32] = 0xFF804020;
        for (index = 0; index < 3; index++) {
            vertices[index].texture0[0] = 1; vertices[index].texture0[1] = vertices[index].texture0[2] = 0;
        }
        method(0x1B00, 0x6000); method(0x1B04, (6u << 8) | (1u << 16) | 4u);
        method(0x1E70, 3); method(0x0AC0, 0x08200000); method(0x1D94, 0xF0);
        draw(5, 3);
        check_color("guest cube metadata and aligned face decoding", pixel(3, 3), 0xFF804020);
        method(0x1E70, 1); method(0x1D94, 0xF0);
        draw(5, 3);
        check_color("guest projective coordinates select cube storage", pixel(3, 3), 0xFF804020);
        method(0x1E70, 3);
        method(0x1B04, (6u << 8) | (1u << 16)); method(0x1D94, 0xF0);
        draw(5, 3);
        check_color("guest cube coordinates accept non-cube storage", pixel(3, 3), 0xFF804020);
        bind_texture(0, 0x3000, 0xFFFFFFFF); method(0x1E70, 1); method(0x0AC0, 0x08040000);
        method(0x1E60, 0); method(0x0288, 0); method(0x028C, 0);
        method(0x1E70, 5); method(0x17F8, 8); method(0x1D94, 0xF0);
        draw(5, 3);
        check_color("guest clip register discards nonnegative Q", pixel(3, 3), 0xFF000000);
        method(0x17F8, 0); method(0x1D94, 0xF0);
        draw(5, 3);
        check_color("guest clip register mutation restores diffuse draw", pixel(3, 3), 0xFF204080);
        method(0x1E60, 1); method(0x0288, 0xC); method(0x028C, 0x1C80); method(0x1E70, 1);
        {
            uint32_t texels[16];
            float saved_texture1[3][4];
            const float producer_coordinates[4] = {0.375f,0.625f,0.875f,0.125f};
            for (index = 0; index < 16; index++) texels[index] = 0xFF000000u | ((index + 1) * 0x00090703u);
            xbox_swizzle_rect((uint8_t *)memory + 0x7000, texels, 4, 4, 4);
            for (index = 0; index < 3; index++) {
                memcpy(saved_texture1[index], vertices[index].texture1, sizeof saved_texture1[index]);
                memcpy(vertices[index].texture1, producer_coordinates, sizeof producer_coordinates);
            }
            bind_texture(0, 0x7200, 0xDF205F9F); method(0x1B04, (6u << 8) | (1u << 16) | 0x20u);
            method(0x1B80, 0x7000); method(0x1B84, (6u << 8) | (1u << 16) | (2u << 20) | (2u << 24) | 0x20u);
            method(0x1B88, 0x303); method(0x1B90, 16u << 16);
            method(0x0AC0, 0x0A200000); method(0x0260, 0x0000201A);
            method(0x1E70, 1u | (4u << 5) | (15u << 10)); method(0x1E78, 0); method(0x1D94, 0xF0);
            draw(5, 3);
            check_color("guest dependent AR consumes sampled stage zero", pixel(3, 3), texels[3]);
            method(0x1E78, 1u << 16); method(0x1D94, 0xF0);
            draw(5, 3);
            check_color("guest dependent input register selects stage one", pixel(3, 3), texels[4]);
            method(0x1E70, 1u | (4u << 5) | (16u << 10)); method(0x1D94, 0xF0);
            draw(5, 3);
            check_color("guest dependent GB reads green and blue", pixel(3, 3), texels[14]);
            {
                const uint32_t expected_dot_texels[4] = {13,9,10,6};
                uint32_t mapping;
                float_method(0x1AB0, 0); float_method(0x1AB4, 1); float_method(0x1AB8, 0); float_method(0x1ABC, 0);
                for (index = 0; index < 3; index++) {
                    vertices[index].texture1[0] = 1; vertices[index].texture1[1] = vertices[index].texture1[2] = vertices[index].texture1[3] = 0;
                }
                bind_texture(0, 0x7200, 0xFF40C020); method(0x1B04, (6u << 8) | (1u << 16) | 0x20u);
                method(0x1B88, 0x101); method(0x1E78, 0); method(0x1E70, 1u | (17u << 5) | (9u << 10));
                for (mapping = 0; mapping < 4; mapping++) {
                    method(0x1E74, mapping | (mapping << 4)); method(0x1D94, 0xF0);
                    draw(5, 3);
                    check_color("guest dot mapping register samples swizzled texture", pixel(3, 3), texels[expected_dot_texels[mapping]]);
                }
                method(0x1E74, 0); method(0x1E78, 1u << 16); method(0x1D94, 0xF0);
                draw(5, 3);
                /* The console would read zero here (texels[1]). The renderer
                 * does not have a DOTPRODUCT stage as a source, and says so:
                 * the draw is left out, not drawn wrong. */
                check_color("dot texture reading a DOTPRODUCT stage is left out", pixel(3, 3), 0xFF000000);
                method(0x1E78, 0); method(0x1E74, 1u << 4); method(0x1D94, 0xF0);
                draw(5, 3);
                check_color("guest dot mappings retain independent stage fields", pixel(3, 3), texels[9]);
                method(0x1E74, 0); float_method(0x1AB4, 0); float_method(0x1ABC, 1);
            }
            for (index = 0; index < 3; index++) memcpy(vertices[index].texture1, saved_texture1[index], sizeof saved_texture1[index]);
            bind_texture(0, 0x3000, 0xFFFFFFFF); method(0x1E70, 1); method(0x1E78, 0);
            method(0x0AC0, 0x08040000); method(0x0260, 0x00002014);
        }
    }
    if (getenv("NV2A_SHADER_BENCH")) {
        clock_t started;
        uint32_t checksum = 0;
        method(0x0200, 128u << 16);
        method(0x0204, 128u << 16);
        method(0x020C, 512u | (512u << 16));
        method(0x0210, 0x8000);
        method(0x176C, (sizeof(TestVertex) << 8) | 0x42);
        upload_program();
        method(0x0AC0, 0x08040000);
        method(0x0260, 0x18200000);
        if (getenv("NV2A_SHADER_BENCH_GENERAL")) {
            method(0x1E60, 2);
            method(0x0AC4, 0x0C200000);
            method(0x0264, 0x1C200000);
            method(0x1E44, 0xC00);
            method(0x0AA4, 0xC00);
        }
        method(0x0304, 1);
        method(0x0344, 0x0302);
        method(0x0348, 0x0303);
        memory[0x3000 / 4] = 0x80804020;
        vertices[1].position[0] = 128;
        vertices[2].position[1] = 128;
        for (index = 0; index < 3; index++) {
            vertices[index].diffuse[0] = 0.5f;
            vertices[index].diffuse[1] = 0.25f;
            vertices[index].diffuse[2] = vertices[index].diffuse[3] = 1;
        }
        started = clock();
        for (index = 0; index < 256; index++) draw(5, 3);
        for (index = 0; index < 128 * 128; index++)
            checksum = checksum * 33u + memory[0x8000 / 4 + index];
        check("benchmark preserves menu shader color", memory[0x8000 / 4 + 3 * 128 + 3] == 0x80401020);
        printf("menu shader benchmark: %.3f ms checksum %08X\n",
                1000.0 * (double)(clock() - started) / CLOCKS_PER_SEC, checksum);
        method(0x0304, 0);
        method(0x1E60, 1);
        method(0x0260, 0x18140000);
        draw(5, 3);
        check("affine modulation preserves texture times diffuse alpha", memory[0x8000 / 4 + 3 * 128 + 3] == 0x80401020);
        method(0x0260, 0x14200000);
        draw(5, 3);
        check("affine modulation preserves diffuse-only alpha", memory[0x8000 / 4 + 3 * 128 + 3] == 0xFF401020);
    }
    check_color("a draw after a pass without buffers has its own again", nv2a_gpu_test_rebind(), 0xFF00FF00);
    printf("nv2a_shader_smoke: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}