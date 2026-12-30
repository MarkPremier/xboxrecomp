/*
 * The kernel bridge.
 *
 * A title does not call the kernel by name. Its indirect calls land on a
 * thunk table that xbox_kernel_bridge_init() has rewritten to synthetic VAs,
 * and kernel_thunk_dispatch turns each of those into a bridge_* function.
 * That is the path the runtime actually executes, and it is easy to leave
 * untested: bridge_* functions are static and read guest CPU state rather
 * than taking arguments, so they cannot be called directly.
 *
 * They are reachable all the same. recomp_lookup_kernel is not static: given
 * a buffer standing in for guest memory it selects the slot and hands back
 * the dispatcher. tests/kernel_directory uses the same seam for the directory
 * ABI; this one covers kernel memory ordinals.
 *
 * Checked here with ordinal 173, MmGetPhysicalAddress, which had two
 * implementations that disagreed -- the bridge translating through the
 * contiguous window and xbox_MmGetPhysicalAddress returning its argument
 * unchanged. The bridge now calls the latter, and that delegation is what
 * these checks pin: asserting only on xbox_MmGetPhysicalAddress leaves a
 * bridge that stops delegating entirely green.
 */
/* kernel.h brings the NT type vocabulary: <windows.h> on Windows, the
 * shim in platform/xbox_winnt.h elsewhere. Nothing below is
 * platform-specific. */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; a regression harness has no title, and a
 * static archive resolves only what gets pulled in. Nothing here calls a
 * guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* The seam, plus the guest CPU state the dispatcher reads and writes. */
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-58s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    const uint32_t THUNK_VA = 0x10000, STACK_VA = 0x20000;

    uint8_t *mem = VirtualAlloc(NULL, 16 * 1024 * 1024,
                                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(mem != NULL, "guest memory stand-in allocated", NULL);
    if (!mem) {
        printf("\n%d failure(s); the rest needs guest memory.\n", failures);
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    /* Imports in the form an XBE stores them: 0x80000000 | ordinal. */
    const uint32_t ordinals[] = {173, 189, 197, 187, 225, 113, 158};
    uint32_t *thunks = (uint32_t *)(mem + THUNK_VA);
    for (size_t i = 0; i < sizeof ordinals / sizeof ordinals[0]; i++)
        thunks[i] = 0x80000000u | ordinals[i];
    /* Serious Sam has XPP instruction words just before its import table.
     * Preserve them, while still finding a valid extra run across a NULL. */
    *(uint32_t *)(mem + THUNK_VA - 8) = 0x80000000u | 173u;
    *(uint32_t *)(mem + THUNK_VA - 12) = 0x80000000u;
    *(uint32_t *)(mem + THUNK_VA - 16) = 0x8000017Bu;
    *(uint32_t *)(mem + THUNK_VA - 20) = 0xD151E880u;
    xbox_kernel_set_thunk_address(THUNK_VA, sizeof ordinals / sizeof ordinals[0]);
    xbox_kernel_bridge_init();

    check(recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA - 8)) != NULL,
          "valid extra import found across a NULL separator", NULL);
    check(*(uint32_t *)(mem + THUNK_VA - 12) == 0x80000000u,
          "ordinal zero marker preserved as ordinary data", NULL);
    check(*(uint32_t *)(mem + THUNK_VA - 16) == 0x8000017Bu,
          "ordinal above kernel export range preserved", NULL);
    check(*(uint32_t *)(mem + THUNK_VA - 20) == 0xD151E880u,
          "Serious Sam XPP instruction word preserved", NULL);

    /* bridge_init rewrites the entry in place to a synthetic VA. */
    recomp_func_t fn = recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA));
    check(fn != NULL, "ordinal 173 resolves to a bridge entry point",
          "the thunk entry was not rewritten to a synthetic VA");

    if (fn) {
        /* stdcall: the guest pushed a return address, then the argument. */
        uint32_t *sp = (uint32_t *)(mem + STACK_VA);
        sp[0] = 0xBEEF0001u;          /* guest return address */
        sp[1] = 0x80001000u;          /* inside the contiguous window */
        g_esp = STACK_VA;
        g_eax = 0xDEADBEEFu;
        fn();

        char detail[128];
        snprintf(detail, sizeof detail,
                 "bridge returned 0x%08X, expected 0x00001000", g_eax);
        check(g_eax == 0x00001000u,
              "ordinal 173 translates through the contiguous window", detail);

        /* And the argument must come off the guest stack. A wrong
         * stdcall_args_for_ordinal entry corrupts the caller's frame away
         * from the call, with nothing naming the ordinal. */
        snprintf(detail, sizeof detail, "esp is 0x%08X, expected 0x%08X",
                 g_esp, STACK_VA + 8);
        check(g_esp == STACK_VA + 8,
              "ordinal 173 pops its stdcall argument", detail);
    }

    if (recomp_lookup_kernel(thunks[1]) && recomp_lookup_kernel(thunks[2]) &&
        recomp_lookup_kernel(thunks[3]) && recomp_lookup_kernel(thunks[4])) {
        uint32_t *sp = (uint32_t *)(mem + STACK_VA);
        const uint32_t original_va = STACK_VA + 0x100;
        const uint32_t duplicate_va = original_va + 4;
        for (uint32_t options = 2; options <= 3; options++) {
            sp[1] = original_va;
            sp[2] = sp[3] = sp[4] = 0;
            g_esp = STACK_VA;
            recomp_lookup_kernel(thunks[1])();
            uint32_t original = *(uint32_t *)(mem + original_va);
            check(g_eax == 0 && original != 0, "event created", NULL);
            if (g_eax || !original)
                continue;

            sp[1] = original;
            sp[2] = duplicate_va;
            sp[3] = options;
            g_esp = STACK_VA;
            recomp_lookup_kernel(thunks[2])();
            uint32_t copy = *(uint32_t *)(mem + duplicate_va);
            check(g_eax == 0 && copy != 0, "duplicate created", NULL);
            if (g_eax || !copy)
                continue;

            if (!(options & 1)) {
                check(copy != original, "open duplicate has its own token", NULL);
                sp[1] = original;
                g_esp = STACK_VA;
                recomp_lookup_kernel(thunks[3])();
                check(g_eax == 0, "original closes independently", NULL);
            }
            sp[1] = copy;
            sp[2] = 0;
            g_esp = STACK_VA;
            recomp_lookup_kernel(thunks[4])();
            check(g_eax == 0, "duplicate still signals after source closes", NULL);
            sp[1] = copy;
            g_esp = STACK_VA;
            recomp_lookup_kernel(thunks[3])();
            check(g_eax == 0, "duplicate can be closed", NULL);
        }
    } else {
        check(0, "event, duplicate and close ordinals resolve", NULL);
    }

    /* A guest KTIMER is an object VA, not a host handle. The multimedia
     * worker in Serious Sam waits on these through the multiple-object API. */
    {
        const uint32_t timer = 0x30000, list = 0x31000, timeout = 0x32000;
        uint32_t *sp = (uint32_t *)(mem + STACK_VA);
        recomp_func_t init = recomp_lookup_kernel(thunks[5]);
        recomp_func_t wait = recomp_lookup_kernel(thunks[6]);
        check(init != NULL && wait != NULL, "timer and multiple-wait imports resolve", NULL);
        if (init && wait) {
            sp[0] = 0xBEEF0001u; sp[1] = timer; sp[2] = 1;
            g_esp = STACK_VA;
            init = recomp_lookup_kernel(thunks[5]);
            init();
            *(uint32_t *)(mem + list) = timer;
            for (int pass = 0; pass < 2; pass++) {
                if (pass) {
                    extern int xbox_KeObjectSignal(uint32_t guest_va);
                    check(xbox_KeObjectSignal(timer) == 0, "guest timer object signaled", NULL);
                }
                sp[0] = 0xBEEF0001u;
                sp[1] = 1; sp[2] = list; sp[3] = 1; sp[4] = 6;
                sp[5] = 1; sp[6] = 0; sp[7] = timeout; sp[8] = 0;
                g_esp = STACK_VA;
                wait = recomp_lookup_kernel(thunks[6]);
                wait();
                check(g_eax == (pass ? 0u : 0x102u),
                      pass ? "multiple wait observes signaled guest timer" :
                             "multiple wait times out on unsignaled guest timer", NULL);
                check(g_esp == STACK_VA + 36, "multiple wait pops all eight arguments", NULL);
            }
        }
    }

    VirtualFree(mem, 0, MEM_RELEASE);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
