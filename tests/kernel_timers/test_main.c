/*
 * Kernel timers without a DPC, as the XDK's timeSetEvent uses them: a one-shot
 * timer set again and again for the next multiple of the period by
 * KeQueryInterruptTime, and a thread that waits for it.
 *
 *   1. A 50 ms schedule is kept to the millisecond, not to Windows' tick.
 *   2. A timer set for now (due time 0, a call that is late) still wakes.
 *   3. A periodic timer keeps its rate.
 *   4. A cancelled timer does not fire.
 *
 * Late wake-ups are counted, not forbidden: the machine may be busy.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_edx, g_esp;

enum { S_INIT, S_SETEX, S_WAIT, S_CANCEL, S_TIME, N_SLOTS };
static const uint32_t ORD[N_SLOTS] = {
    113,   /* KeInitializeTimerEx */
    150,   /* KeSetTimerEx */
    159,   /* KeWaitForSingleObject */
    97,    /* KeCancelTimer */
    125,   /* KeQueryInterruptTime */
};

#define STATUS_TIMEOUT 0x00000102u

static uint32_t scratch;                 /* guest VA of a 64 KB block */
#define THUNK_VA (scratch)
#define STACK_VA (scratch + 0x1000)
#define ZERO_VA  (scratch + 0x2000)      /* a LARGE_INTEGER timeout of 0 */
#define TIMER_VA (scratch + 0x3000)

static uint32_t slot_va[N_SLOTS];
static int failures;

static uint32_t *G(uint32_t va)
{
    return (uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static uint32_t call(int slot, int nargs, const uint32_t *args)
{
    uint32_t *sp = G(STACK_VA);
    int i;

    sp[0] = 0xBEEF0001u;
    for (i = 0; i < nargs; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(slot_va[slot])();
    return g_eax;
}

static long long guest_time(void)
{
    uint32_t low = call(S_TIME, 0, NULL);
    return (long long)((uint64_t)g_edx << 32 | low);
}

static void set_timer(long long due, uint32_t period)
{
    uint32_t args[5] = { TIMER_VA, (uint32_t)due, (uint32_t)((uint64_t)due >> 32), period, 0 };
    call(S_SETEX, 5, args);
}

/* Waits at most MS; returns whether the timer fired. */
static int wait_timer(int ms)
{
    uint32_t args[5] = { TIMER_VA, 0, 0, 0, ZERO_VA };
    long long due = -(long long)ms * 10000;
    G(ZERO_VA)[0] = (uint32_t)due;
    G(ZERO_VA)[1] = (uint32_t)((uint64_t)due >> 32);
    return call(S_WAIT, 5, args) == 0;
}

static double host_ms(void)
{
    LARGE_INTEGER f, n;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&n);
    return (double)n.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void run(void)
{
    char detail[120];
    int i, late = 0, early = 0, lost = 0;
    long long next = guest_time(), before = next;
    double start = host_ms(), steps = 0;

    { uint32_t args[2] = { TIMER_VA, 1 }; call(S_INIT, 2, args); }

    for (i = 1; i <= 60; i++) {                   /* 3 s of timeSetEvent(50) */
        double off;
        long long wait;
        next += 50 * 10000;
        wait = guest_time() - next;               /* negative: still to come */
        set_timer(wait > 0 ? 0 : wait, 0);
        if (!wait_timer(1000)) lost++;
        off = host_ms() - start - i * 50.0;
        if (off > 4) late++;
        if (off < -2) early++;
    }
    snprintf(detail, sizeof detail, "%d late, %d early, %d lost of 60", late, early, lost);
    check(late <= 6 && !early && !lost, "a 50 ms schedule is kept to the millisecond", detail);

    for (i = 0, lost = 0; i < 2000; i++) {
        set_timer(0, 0);
        if (!wait_timer(500)) lost++;
    }
    snprintf(detail, sizeof detail, "%d of 2000 lost", lost);
    check(!lost, "a timer due at once always wakes", detail);

    start = host_ms();
    set_timer(-20 * 10000, 20);
    for (i = 0, lost = 0; i < 50; i++)
        if (!wait_timer(500)) lost++;
    steps = (host_ms() - start) / 50;
    snprintf(detail, sizeof detail, "%.2f ms apart, %d lost", steps, lost);
    check(!lost && steps > 19.5 && steps < 20.5, "a periodic timer of 20 ms keeps its rate", detail);

    { uint32_t args[1] = { TIMER_VA }; call(S_CANCEL, 1, args); }
    wait_timer(1);                                /* one that had just fired */
    check(!wait_timer(60), "a cancelled timer does not fire", NULL);

    start = host_ms(); before = guest_time();
    while (host_ms() - start < 200) (void)guest_time();
    steps = (double)(guest_time() - before) / 10000.0;
    snprintf(detail, sizeof detail, "%.0f ms", steps);
    check(steps >= 198 && steps <= 204, "the interrupt time runs with the clock", detail);
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    buf = malloc((size_t)n);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    size_t xbe_len = 0;
    unsigned char *xbe;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    scratch = xbox_HeapAlloc(0x10000, 4096);
    for (i = 0; i < N_SLOTS; i++)
        *G(THUNK_VA + 4 * i) = 0x80000000u | ORD[i];
    xbox_kernel_set_thunk_address(THUNK_VA, N_SLOTS);
    xbox_kernel_bridge_init();
    for (i = 0; i < N_SLOTS; i++) {
        slot_va[i] = *G(THUNK_VA + 4 * i);
        if (!recomp_lookup_kernel(slot_va[i])) {
            printf("ordinal %u did not resolve to a bridge entry point\n", ORD[i]);
            return 2;
        }
    }
    run();

    xbox_MemoryLayoutShutdown();
    free(xbe);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
