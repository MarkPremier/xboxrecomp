/* The whole of a running title, saved and put back (state_save.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "gpu_queue.h"
#include "state_save.h"
#if defined(_MSC_VER)
#define STATE_TLS __declspec(thread)
#else
#define STATE_TLS __thread
#include <unistd.h>
#endif

extern void xbox_GuestAudioGuardEnter(void);
extern void xbox_GuestAudioGuardLeave(void);
extern int xbox_GuestThreadsRunning(void);
extern int xbox_IrqlRaisedCount(void);

#define FILE_MAGIC 0x54535158u          /* "XQST" */
#define FILE_VERSION 1u

typedef struct { char name[16]; uint32_t version, pad; uint64_t bytes; } BlockHeader;
typedef struct { uint32_t magic, version; uint64_t bytes, sum; } FileHeader;

/* ---- blocks ---- */

void xbox_StateRefuse(XboxState *state, const char *why)
{
    if (!state->refused) state->refused = why;
}

static int state_room(XboxState *state, size_t more)
{
    if (state->refused) return 0;
    if (state->size + more > state->room) {
        size_t room = state->room ? state->room : (size_t)96 << 20;
        uint8_t *grown;
        while (room < state->size + more) room += room / 2;
        grown = (uint8_t *)realloc(state->data, room);
        if (!grown) { xbox_StateRefuse(state, "not enough memory"); return 0; }
        state->data = grown;
        state->room = room;
    }
    return 1;
}

static void state_close(XboxState *state)
{
    if (state->pass == XBOX_STATE_SAVE && state->open != (size_t)-1) {
        uint64_t bytes = state->size - state->open - sizeof(BlockHeader);
        memcpy(state->data + state->open + offsetof(BlockHeader, bytes), &bytes, sizeof bytes);
        state->open = (size_t)-1;
    }
}

int xbox_StateBlock(XboxState *state, const char *name, uint32_t version)
{
    BlockHeader header;
    size_t at = 0;
    state_close(state);
    state->at = state->end = 0;
    if (state->refused) return 0;
    if (state->pass == XBOX_STATE_SAVE) {
        memset(&header, 0, sizeof header);
        snprintf(header.name, sizeof header.name, "%s", name);
        header.version = version;
        if (!state_room(state, sizeof header)) return 0;
        state->open = state->size;
        memcpy(state->data + state->size, &header, sizeof header);
        state->size += sizeof header;
        return 1;
    }
    while (state->size - at >= sizeof header) {
        memcpy(&header, state->data + at, sizeof header);
        at += sizeof header;
        if (header.bytes > state->size - at) break;
        if (!strncmp(header.name, name, sizeof header.name - 1)) {
            if (header.version != version) return 0;
            state->at = at;
            state->end = at + (size_t)header.bytes;
            return 1;
        }
        at += (size_t)header.bytes;
    }
    return 0;
}

size_t xbox_StateLeft(const XboxState *state) { return state->end - state->at; }

static void state_move(XboxState *state, void *data, size_t bytes, int read)
{
    if (state->refused) return;
    if (state->pass == XBOX_STATE_SAVE) {
        if (!state_room(state, bytes)) return;
        memcpy(state->data + state->size, data, bytes);
        state->size += bytes;
        return;
    }
    if (bytes > state->end - state->at) {
        xbox_StateRefuse(state, "it was made by another version");
        return;
    }
    if (read) memcpy(data, state->data + state->at, bytes);
    state->at += bytes;
}

void xbox_StateBytes(XboxState *state, void *data, size_t bytes)
{
    state_move(state, data, bytes, state->pass == XBOX_STATE_LOAD);
}

void xbox_StateValue(XboxState *state, void *data, size_t bytes)
{
    state_move(state, data, bytes, 1);
}

void xbox_StateVariable(XboxState *state, const char *name, void *data, size_t bytes)
{
    if (xbox_StateBlock(state, name, (uint32_t)bytes)) xbox_StateBytes(state, data, bytes);
    else if (state->pass == XBOX_STATE_LOAD) memset(data, 0, bytes);
}

/* ---- the game thread's registers ---- */

extern STATE_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp, g_ebp;
extern STATE_TLS uint32_t g_seh_ebp, g_fs_base, g_eflags;
extern STATE_TLS double g_fp_stack[8];
extern STATE_TLS int g_fp_top, g_fp_cmp, g_df;
extern STATE_TLS uint16_t g_fp_control_word, g_fp_cc;

static void registers_state(XboxState *state)
{
    uint32_t esp = g_esp, fs = g_fs_base;
    if (!xbox_StateBlock(state, "registers", 1)) {
        xbox_StateRefuse(state, "it was made by another version");
        return;
    }
    /* Taken and given at one point of the main loop: the host's own calls
     * stand where they stood only if the guest's stack does. */
    xbox_StateValue(state, &esp, sizeof esp);
    xbox_StateValue(state, &fs, sizeof fs);
    if (esp != g_esp || fs != g_fs_base) {
        xbox_StateRefuse(state, "it was made at another point of the game");
        return;
    }
    xbox_StateBytes(state, &g_eax, 4); xbox_StateBytes(state, &g_ecx, 4);
    xbox_StateBytes(state, &g_edx, 4); xbox_StateBytes(state, &g_ebx, 4);
    xbox_StateBytes(state, &g_esi, 4); xbox_StateBytes(state, &g_edi, 4);
    xbox_StateBytes(state, &g_ebp, 4); xbox_StateBytes(state, &g_seh_ebp, 4);
    xbox_StateBytes(state, &g_eflags, 4);
    xbox_StateBytes(state, g_fp_stack, sizeof g_fp_stack);
    xbox_StateBytes(state, &g_fp_top, sizeof g_fp_top);
    xbox_StateBytes(state, &g_fp_cmp, sizeof g_fp_cmp);
    xbox_StateBytes(state, &g_df, sizeof g_df);
    xbox_StateBytes(state, &g_fp_control_word, sizeof g_fp_control_word);
    xbox_StateBytes(state, &g_fp_cc, sizeof g_fp_cc);
}

/* ---- all of it ---- */

static const char *state_possible(void)
{
    if (xbox_GpuQueueUse() != GPU_QUEUE_DRAW) return "the graphics chip is emulated";
    if (!xbox_SoundInUse()) return "the sound chip is emulated";
    if (xbox_GuestThreadsRunning()) return "the game is busy";
    if (xbox_IrqlRaisedCount() > 0) return "the game is busy";
    return NULL;
}

/* Memory comes last: it is what the rest of a load is measured against. */
static void state_visit(XboxState *state, XboxStateVisit title)
{
    registers_state(state);
    xbox_BridgeState(state);
    xbox_ClockState(state);
    xbox_SoundState(state);
    xbox_GpuStateVisit(state);
    if (title) title(state);
    xbox_MemoryState(state);
    state_close(state);
}

uint8_t *xbox_StateTake(XboxStateVisit title, size_t *size, const char **why)
{
    XboxState state;
    *size = 0;
    if ((*why = state_possible()) != NULL) return NULL;
    memset(&state, 0, sizeof state);
    state.pass = XBOX_STATE_SAVE;
    state.open = (size_t)-1;
    xbox_GpuSettle(0);
    xbox_GuestAudioGuardEnter();
    xbox_SoundHold(1);
    state_visit(&state, title);
    xbox_SoundHold(0);
    xbox_GuestAudioGuardLeave();
    if (state.refused) {
        *why = state.refused;
        free(state.data);
        return NULL;
    }
    *size = state.size;
    return state.data;
}

int xbox_StateGive(const uint8_t *data, size_t size, XboxStateVisit title, const char **why)
{
    XboxState state;
    if ((*why = state_possible()) != NULL) return 0;
    memset(&state, 0, sizeof state);
    state.open = (size_t)-1;
    state.data = (uint8_t *)(uintptr_t)data;        /* only read */
    state.size = size;
    state.pass = XBOX_STATE_CHECK;
    xbox_GpuSettle(0);                  /* what it still had to do may want the guard */
    xbox_GuestAudioGuardEnter();
    state_visit(&state, title);
    if (!state.refused) {
        xbox_GpuSettle(1);
        xbox_SoundHold(1);
        state.pass = XBOX_STATE_LOAD;
        state_visit(&state, title);
        xbox_SoundHold(0);
        if (state.refused) {            /* what _CHECK passed cannot fail: do not play on half of each */
            fprintf(stderr, "[STATE] the load failed half way: %s\n", state.refused);
            fflush(stderr);
            abort();
        }
    }
    xbox_BridgeStateDone(&state);
    xbox_GuestAudioGuardLeave();
    *why = state.refused;
    return state.refused == NULL;
}

/* ---- the file ---- */

static uint64_t state_sum(const uint8_t *data, size_t bytes)
{
    uint64_t sum = 0xCBF29CE484222325ull ^ bytes, word;
    size_t i;
    for (i = 0; i + 8 <= bytes; i += 8) {
        memcpy(&word, data + i, 8);
        sum = (sum ^ word) * 0x9E3779B97F4A7C15ull;
        sum ^= sum >> 32;
    }
    for (; i < bytes; i++) sum = (sum ^ data[i]) * 0x100000001B3ull;
    return sum;
}

static int state_replace(const char *from, const char *to)
{
#ifdef _WIN32
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return rename(from, to) == 0;
#endif
}

int xbox_StateWriteFile(const char *path, const uint8_t *data, size_t size)
{
    FileHeader header = {FILE_MAGIC, FILE_VERSION, size, 0};
    char part[1024];
    FILE *file;
    int good;
    if (snprintf(part, sizeof part, "%s.part", path) >= (int)sizeof part) return 0;
    if (!(file = fopen(part, "wb"))) return 0;
    header.sum = state_sum(data, size);
    good = fwrite(&header, sizeof header, 1, file) == 1 && fwrite(data, 1, size, file) == size;
    good = fflush(file) == 0 && good;
#ifndef _WIN32
    good = fsync(fileno(file)) == 0 && good;
#endif
    good = fclose(file) == 0 && good;
    if (good) good = state_replace(part, path);
    if (!good) remove(part);
    return good;
}

uint8_t *xbox_StateReadFile(const char *path, size_t *size, const char **why)
{
    FileHeader header;
    uint8_t *data = NULL;
    FILE *file = fopen(path, "rb");
    *size = 0;
    *why = "there is none";
    if (!file) return NULL;
    *why = "the file is damaged";
    if (fread(&header, sizeof header, 1, file) == 1 && header.magic == FILE_MAGIC) {
        if (header.version != FILE_VERSION) *why = "it was made by another version";
        else if (header.bytes && header.bytes < ((uint64_t)1 << 30)) {
            data = (uint8_t *)malloc((size_t)header.bytes);
            if (!data) *why = "not enough memory";
            else if (fread(data, 1, (size_t)header.bytes, file) != header.bytes ||
                     state_sum(data, (size_t)header.bytes) != header.sum) {
                free(data);
                data = NULL;
            } else {
                *size = (size_t)header.bytes;
                *why = NULL;
            }
        }
    }
    fclose(file);
    return data;
}
